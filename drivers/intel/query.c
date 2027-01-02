/* query.h. The answers follow Linux's i915 (NOTICE.md). On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <stddef.h>
#include <string.h>
#include "query.h"
#include "gpu_abi.h"
#include "c3os_syscall.h"

#define MAX_ITEMS       16
#define MAX_SUBSLICES   6                       /* Gen12: one slice of six dual subslices of 16 units */
#define MAX_EUS         16

/* 1 and *value, or -errno. The "has" parameters are what submission has to provide when it is written. */
static long param(const struct igd_gpu_info *info, int32_t id, int *value)
{
    switch (id) {
    case I915_PARAM_CHIPSET_ID:             *value = info->device_id; break;
    case I915_PARAM_REVISION:               *value = info->revision; break;
    case I915_PARAM_CS_TIMESTAMP_FREQUENCY:
        if (!info->cs_timestamp_hz) return -C3_ENODEV;
        *value = (int)info->cs_timestamp_hz;
        break;
    case I915_PARAM_HAS_EXECBUF2:
    case I915_PARAM_HAS_WAIT_TIMEOUT:
    case I915_PARAM_HAS_EXEC_SOFTPIN:
    case I915_PARAM_HAS_EXEC_ASYNC:
    case I915_PARAM_HAS_EXEC_CAPTURE:
    case I915_PARAM_HAS_EXEC_FENCE_ARRAY:
    case I915_PARAM_HAS_EXEC_TIMELINE_FENCES:
        *value = 1;
        break;
    case I915_PARAM_HAS_CONTEXT_ISOLATION:  /* a bit for each engine class below */
        *value = 1 << I915_ENGINE_CLASS_RENDER | 1 << I915_ENGINE_CLASS_COPY;
        break;
    case I915_PARAM_MMAP_GTT_VERSION:       *value = 4; break;      /* 4: MMAP_OFFSET */
    case I915_PARAM_HAS_USERPTR_PROBE:
    case I915_PARAM_HAS_CONTEXT_FREQ_HINT:  *value = 0; break;
    /* ANV takes -ENODEV here to mean that the feature is not there, without trying it */
    case I915_PARAM_PXP_STATUS:
    case I915_PARAM_HUC_STATUS:             return -C3_ENODEV;
    default:                                return -C3_EINVAL;
    }
    return 0;
}

/* Each answer is written to 'out' (zeroed, large enough for every one); its length, or -errno */
static int topology(const struct igd_gpu_info *info, uint8_t *out)
{
    if (!info->subslices || !info->eus) return -C3_ENODEV;
    /* one byte of slices, one of subslices, then two of units for each subslice */
    struct drm_i915_query_topology_info t = {
        .max_slices = 1, .max_subslices = MAX_SUBSLICES, .max_eus_per_subslice = MAX_EUS,
        .subslice_offset = 1, .subslice_stride = 1, .eu_offset = 2, .eu_stride = 2,
    };
    memcpy(out, &t, sizeof(t));
    uint8_t *mask = out + sizeof(t);
    mask[0] = 1;
    mask[1] = info->subslices & ((1u << MAX_SUBSLICES) - 1);
    for (int s = 0; s < MAX_SUBSLICES; s++)
        if (mask[1] & 1u << s) {
            mask[t.eu_offset + s * t.eu_stride] = (uint8_t)info->eus;
            mask[t.eu_offset + s * t.eu_stride + 1] = (uint8_t)(info->eus >> 8);
        }
    return sizeof(t) + t.eu_offset + MAX_SUBSLICES * t.eu_stride;
}

/* The render and the copy engine, which every Gen12 has. Which video engines there are is in a fuse register, and
 * nothing here would use them. */
static int engines(uint8_t *out)
{
    static const uint16_t class[] = { I915_ENGINE_CLASS_RENDER, I915_ENGINE_CLASS_COPY };
    struct drm_i915_query_engine_info head = { .num_engines = 2 };
    memcpy(out, &head, sizeof(head));
    for (int i = 0; i < 2; i++) {
        struct drm_i915_engine_info e = { .engine_class = class[i], .flags = I915_ENGINE_INFO_HAS_LOGICAL_INSTANCE };
        memcpy(out + sizeof(head) + i * sizeof(e), &e, sizeof(e));
    }
    return sizeof(head) + 2 * sizeof(struct drm_i915_engine_info);
}

/* One region: the machine's RAM. As i915 tells a program without privileges, all of it counts as unallocated. */
static int regions(const struct igd_mem *mem, uint8_t *out)
{
    struct drm_i915_query_memory_regions head = { .num_regions = 1 };
    struct drm_i915_memory_region_info r = {
        .memory_class = I915_MEMORY_CLASS_SYSTEM, .probed_size = mem->ram, .unallocated_size = mem->ram,
        .probed_cpu_visible_size = mem->ram, .unallocated_cpu_visible_size = mem->ram,
    };
    memcpy(out, &head, sizeof(head));
    memcpy(out + sizeof(head), &r, sizeof(r));
    return sizeof(head) + sizeof(r);
}

#define REPLY_MAX   (sizeof(struct drm_i915_query_engine_info) + 2 * sizeof(struct drm_i915_engine_info))

static long query(const struct igd_mem *mem, const struct igd_gpu_info *info, const struct drm_i915_query *q,
                  struct proc *p)
{
    if (q->flags || q->num_items > MAX_ITEMS) return -C3_EINVAL;
    for (uint32_t i = 0; i < q->num_items; i++) {
        uint64_t at = q->items_ptr + i * sizeof(struct drm_i915_query_item);
        struct drm_i915_query_item item;
        if (mem->from_user(p, &item, at, sizeof(item))) return -C3_EFAULT;
        uint8_t reply[REPLY_MAX] = { 0 };
        int n = -C3_EINVAL;
        if (!item.flags) switch (item.query_id) {
        case DRM_I915_QUERY_TOPOLOGY_INFO:  n = topology(info, reply); break;
        case DRM_I915_QUERY_ENGINE_INFO:    n = engines(reply); break;
        case DRM_I915_QUERY_MEMORY_REGIONS: n = regions(mem, reply); break;
        case DRM_I915_QUERY_HWCONFIG_BLOB:  n = -C3_ENODEV; break;          /* GuC firmware has it; none loaded */
        }
        if (n > 0 && item.length) {
            if (item.length < n) n = -C3_EINVAL;
            else if (mem->to_user(p, item.data_ptr, reply, (size_t)n)) return -C3_EFAULT;
        }
        int32_t length = n;
        if (mem->to_user(p, at + offsetof(struct drm_i915_query_item, length), &length, sizeof(length)))
            return -C3_EFAULT;
    }
    return 0;
}

long igd_query_ioctl(const struct igd_mem *mem, const struct igd_gpu_info *info, unsigned nr, void *arg,
                     struct proc *p)
{
    switch (nr) {
    case I915_NR_GETPARAM: {
        const struct drm_i915_getparam *g = arg;
        int value = 0;
        long r = param(info, g->param, &value);
        if (r) return r;
        return mem->to_user(p, g->value, &value, sizeof(value)) ? -C3_EFAULT : 0;
    }
    case I915_NR_QUERY:
        return query(mem, info, arg, p);
    default:
        return -C3_ENOTTY;
    }
}
