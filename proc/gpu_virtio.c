/* The virtio-gpu part of /dev/gpu0 (include/gpu.h; docs/graphics/gpu-device.md): the virtgpu ioctls Mesa's Venus driver
 * calls, on top of drivers/vgpu.h. One Venus context per open file; buffers are host-visible blobs. */
#include "proc.h"
#include "gpu.h"
#include "gpu_abi.h"
#include "gpu_core.h"           /* GPU_HANDLES */
#include "vgpu.h"
#include "c3os_syscall.h"

#define CAPSET_MAX      4096
#define RINGS_MAX       64
#define BOS_MAX         1024        /* buffers one submission may name */

struct virtio_file {
    uint32_t refs;                      /* the open file and every buffer made through it */
    volatile uint32_t ctx;              /* 0: CONTEXT_INIT has not been made */
    uint32_t claimed;                   /* set by the one CONTEXT_INIT that makes it */
    volatile bool early;                /* a buffer was imported before there was a context to attach it to */
};

struct virtio_bo {
    struct gpu_bo bo;                   /* first */
    struct vgpu_blob blob;
    struct virtio_file *file;           /* its context lives as long as the buffer does */
};

/* vgpu's results: no device, refused, over a limit */
static long error(int r) { return r == -3 ? -C3_ENOMEM : r == -2 ? -C3_EINVAL : r ? -C3_EIO : 0; }

static bool ready(void) { return vgpu_info() != NULL; }

static int open(struct gpu_file *f, void **priv)
{
    struct virtio_file *v = kmalloc_owner(sizeof(*v), OWNER_KERNEL);
    if (!v) return -C3_ENOMEM;
    memset(v, 0, sizeof(*v));
    v->refs = 1;
    *priv = v;
    return 0;
}

static void file_put(struct virtio_file *v)
{
    if (__sync_sub_and_fetch(&v->refs, 1)) return;
    if (v->ctx) vgpu_ctx_destroy(v->ctx);
    kfree(v);
}

static void close(void *priv) { file_put(priv); }

static void bo_free(struct gpu_bo *bo)
{
    struct virtio_bo *b = (struct virtio_bo *)bo;
    vgpu_blob_destroy(b->file->ctx, &b->blob);
    file_put(b->file);
    kfree(b);
}

static void *bo_page(struct gpu_bo *bo, uint64_t off, enum gpu_cache *cache)
{
    *cache = GPU_CACHE_WB;                  /* the memory is the host's, which maps it cached */
    return (uint8_t *)((struct virtio_bo *)bo)->blob.ptr + off;
}

/* The renderer lets a context use the buffers attached to it. The one that made the buffer stays attached. A file
 * without a context may import, as on Linux: GBM's own file only looks handles up. CONTEXT_INIT attaches them. */
static int bo_import(void *priv, struct gpu_bo *bo)
{
    struct virtio_file *v = priv;
    const struct virtio_bo *b = (const struct virtio_bo *)bo;
    if (v == b->file) return 0;
    if (!v->ctx) {
        v->early = true;
        __sync_synchronize();               /* then look again: attach_early() reads them the other way round */
    }
    return v->ctx ? (int)error(vgpu_blob_share(v->ctx, &b->blob, true)) : 0;
}

/* What the file had imported when its context was made. Attached twice is as good as once. */
static void attach_early(struct gpu_file *f, struct virtio_file *v)
{
    __sync_synchronize();
    if (!v->early) return;
    for (uint32_t h = 1; h <= GPU_HANDLES; h++) {
        struct gpu_bo *bo = gpu_bo_get(f, h);
        if (!bo) continue;
        if (((struct virtio_bo *)bo)->file != v) vgpu_blob_share(v->ctx, &((struct virtio_bo *)bo)->blob, true);
        gpu_bo_put(bo);
    }
}

static void bo_close(void *priv, struct gpu_bo *bo)
{
    const struct virtio_file *v = priv;
    const struct virtio_bo *b = (const struct virtio_bo *)bo;
    if (v != b->file && v->ctx) vgpu_blob_share(v->ctx, &b->blob, false);
}

static long get_cap(void *priv, uint64_t capability, uint64_t *value)
{
    if (capability != DRM_CAP_SYNCOBJ && capability != DRM_CAP_SYNCOBJ_TIMELINE)
        return -C3_EINVAL;
    *value = 0;                 /* neither yet: Venus then simulates syncobjs over sync files */
    return 0;
}

static long getparam(const struct drm_virtgpu_getparam *a, struct proc *p)
{
    int32_t value;
    switch (a->param) {
    case VIRTGPU_PARAM_3D_FEATURES:
    case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
    case VIRTGPU_PARAM_RESOURCE_BLOB:
    case VIRTGPU_PARAM_HOST_VISIBLE:
    case VIRTGPU_PARAM_CONTEXT_INIT:        value = 1; break;
    case VIRTGPU_PARAM_CROSS_DEVICE:        value = 0; break;
    case VIRTGPU_PARAM_SUPPORTED_CAPSETS:   value = 1 << VIRTGPU_CAPSET_VENUS; break;
    case VIRTGPU_PARAM_BLOB_ALIGNMENT:      value = (int32_t)vgpu_info()->blob_align; break;
    default: return -C3_EINVAL;
    }
    return copy_to_user(p, a->value, &value, sizeof(value)) ? -C3_EFAULT : 0;
}

static long get_caps(const struct drm_virtgpu_get_caps *a, struct proc *p)
{
    if (a->cap_set_id != VIRTGPU_CAPSET_VENUS) return -C3_EINVAL;
    uint8_t *caps = kmalloc_owner(CAPSET_MAX, OWNER_KERNEL);
    if (!caps) return -C3_ENOMEM;
    uint32_t len = 0;
    long r = error(vgpu_capset(a->cap_set_id, caps, CAPSET_MAX, &len));
    if (!r && copy_to_user(p, a->addr, caps, a->size < len ? a->size : len)) r = -C3_EFAULT;
    kfree(caps);
    return r;
}

static long context_init(struct gpu_file *f, struct virtio_file *v, const struct drm_virtgpu_context_init *a,
                         struct proc *p)
{
    bool venus = false;
    if (a->num_params > 8) return -C3_EINVAL;
    for (uint32_t i = 0; i < a->num_params; i++) {
        struct drm_virtgpu_context_set_param param;
        if (copy_from_user(p, &param, a->ctx_set_params + i * sizeof(param), sizeof(param))) return -C3_EFAULT;
        if (param.param == VIRTGPU_CONTEXT_PARAM_CAPSET_ID && param.value == VIRTGPU_CAPSET_VENUS) venus = true;
        else if (param.param == VIRTGPU_CONTEXT_PARAM_NUM_RINGS && param.value <= RINGS_MAX) continue;
        else if (param.param == VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK && !param.value) continue;
        else return -C3_EINVAL;
    }
    if (!venus) return -C3_EINVAL;
    if (__sync_lock_test_and_set(&v->claimed, 1)) return -C3_EEXIST;
    uint32_t ctx;
    long r = error(vgpu_ctx_create(VIRTGPU_CAPSET_VENUS, p->app_id, &ctx));
    if (r) {
        v->claimed = 0;
        return r;
    }
    v->ctx = ctx;
    attach_early(f, v);
    return 0;
}

static void fence_done(void *arg, bool ok) { gpu_fence_signal(arg, ok); }

/* Copy a command stream of the program and submit it on 'ring' with 'fence'; without a fence the call waits
 * until the renderer has consumed it. */
static long submit(uint32_t ctx, uint8_t ring, uint64_t cmds, uint32_t size, struct gpu_fence *fence, struct proc *p)
{
    if (size > VGPU_SUBMIT_MAX || (size & 3)) {
        static bool said;
        if (size > VGPU_SUBMIT_MAX && !said) {
            said = true;
            kprintf("[gpu] %s submits %u bytes of commands at once, more than the %u there is room for\n",
                    p->app_id, (unsigned)size, VGPU_SUBMIT_MAX);
        }
        return -C3_EINVAL;
    }
    uint8_t *copy = kmalloc_owner(VGPU_SUBMIT_MAX, OWNER_KERNEL);
    if (!copy) return -C3_ENOMEM;
    long r = size && copy_from_user(p, copy, cmds, size) ? -C3_EFAULT : 0;
    if (!r) r = error(fence ? vgpu_submit_async(ctx, ring, copy, size, fence_done, fence) : vgpu_submit(ctx, copy, size));
    kfree(copy);
    return r;
}

/* The buffers the program says the commands use (Venus names none) */
static long hold(struct gpu_fence *fence, const struct drm_virtgpu_execbuffer *a, struct proc *p)
{
    if (!a->num_bo_handles) return 0;
    uint32_t *handles = kmalloc_owner(a->num_bo_handles * sizeof(*handles), OWNER_KERNEL);
    if (!handles) return -C3_ENOMEM;
    long r = copy_from_user(p, handles, a->bo_handles, a->num_bo_handles * sizeof(*handles))
                 ? -C3_EFAULT : gpu_fence_hold(fence, handles, NULL, a->num_bo_handles);
    kfree(handles);
    return r;
}

static long execbuffer(struct gpu_file *f, struct virtio_file *v, struct drm_virtgpu_execbuffer *a, struct proc *p)
{
    if (!v->ctx || (a->flags & ~(VIRTGPU_EXECBUF_FENCE_FD_OUT | VIRTGPU_EXECBUF_RING_IDX)) ||
        a->num_bo_handles > BOS_MAX || a->num_in_syncobjs || a->num_out_syncobjs) return -C3_EINVAL;
    uint32_t ring = a->flags & VIRTGPU_EXECBUF_RING_IDX ? a->ring_idx : 0;
    if (ring >= RINGS_MAX) return -C3_EINVAL;
    struct gpu_fence *fence = gpu_fence_new(f);
    if (!fence) return -C3_ENOMEM;
    int fd = -1;
    long r = hold(fence, a, p);
    if (!r && a->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) {
        fd = gpu_fence_fd(fence, p);
        if (fd < 0) r = fd;
    }
    if (!r) r = submit(v->ctx, (uint8_t)ring, a->command, a->size, fence, p);
    if (r) {
        gpu_fence_signal(fence, false);         /* never sent */
        if (fd >= 0) proc_fd_close(p, fd);
    } else if (fd >= 0) {
        a->fence_fd = fd;
    }
    return r;
}

static long create_blob(struct gpu_file *f, struct virtio_file *v, struct drm_virtgpu_resource_create_blob *a,
                        struct proc *p)
{
    uint32_t align = vgpu_info()->blob_align;
    if (!v->ctx || a->blob_mem != VIRTGPU_BLOB_MEM_HOST3D ||
        (a->blob_flags & ~(VIRTGPU_BLOB_FLAG_USE_MAPPABLE | VIRTGPU_BLOB_FLAG_USE_SHAREABLE)) ||
        !a->size || (a->size & (align - 1)) || a->size > VGPU_WINDOW_MAX) return -C3_EINVAL;
    /* commands that make what blob_id names run first */
    long r = a->cmd_size ? submit(v->ctx, 0, a->cmd, a->cmd_size, NULL, p) : 0;
    if (r) return r;
    struct virtio_bo *b = kmalloc_owner(sizeof(*b), OWNER_KERNEL);
    if (!b) return -C3_ENOMEM;
    memset(b, 0, sizeof(*b));
    r = error(vgpu_blob_create(v->ctx, a->blob_id, a->blob_flags, a->size, &b->blob));
    if (r) { kfree(b); return r; }
    b->file = v;
    __sync_add_and_fetch(&v->refs, 1);
    b->bo.size = b->blob.size;
    b->bo.map_size = b->blob.ptr ? b->blob.size : 0;
    int handle = gpu_bo_add(f, &b->bo);
    if (handle < 0) {
        bo_free(&b->bo);
        return handle;
    }
    a->bo_handle = (uint32_t)handle;
    a->res_handle = b->blob.res_id;
    return 0;
}

/* RESOURCE_INFO and MAP of a handle */
static long about(struct gpu_file *f, unsigned nr, void *arg)
{
    uint32_t handle = nr == VIRTGPU_NR_MAP ? ((struct drm_virtgpu_map *)arg)->handle
                                           : ((struct drm_virtgpu_resource_info *)arg)->bo_handle;
    struct gpu_bo *bo = gpu_bo_get(f, handle);
    if (!bo) return -C3_EINVAL;
    long r = 0;
    if (nr == VIRTGPU_NR_MAP) {
        if (bo->map_size) ((struct drm_virtgpu_map *)arg)->offset = (uint64_t)handle << 32;
        else r = -C3_EINVAL;
    } else {
        struct drm_virtgpu_resource_info *i = arg;
        i->res_handle = ((struct virtio_bo *)bo)->blob.res_id;
        i->size = (uint32_t)bo->size;
        i->blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
    }
    gpu_bo_put(bo);
    return r;
}

static long ioctl(struct gpu_file *f, void *priv, unsigned nr, void *arg, struct proc *p)
{
    struct virtio_file *v = priv;
    if (!vgpu_info()) return -C3_EIO;                 /* the device was given up */
    switch (nr) {
    case VIRTGPU_NR_GETPARAM:               return getparam(arg, p);
    case VIRTGPU_NR_GET_CAPS:               return get_caps(arg, p);
    case VIRTGPU_NR_CONTEXT_INIT:           return context_init(f, v, arg, p);
    case VIRTGPU_NR_EXECBUFFER:             return execbuffer(f, v, arg, p);
    case VIRTGPU_NR_RESOURCE_CREATE_BLOB:   return create_blob(f, v, arg, p);
    case VIRTGPU_NR_RESOURCE_INFO:
    case VIRTGPU_NR_MAP:                    return about(f, nr, arg);
    default:                                return -C3_ENOTTY;
    }
}

static const struct gpu_driver driver = {
    .name = "virtio_gpu", .major = 0, .features = GPU_FEATURE_PRIME, .ready = ready, .open = open, .close = close,
    .get_cap = get_cap, .ioctl = ioctl, .bo_free = bo_free, .bo_page = bo_page,
    .bo_import = bo_import, .bo_close = bo_close,
};

void gpu_virtio_init(void) { gpu_register(&driver); }
