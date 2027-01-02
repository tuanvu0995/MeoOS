/* TEST PROGRAM (user/tests): in the image with `make TESTS=1` or IGD_RENDER=1. Not an app.
 *
 * The smallest batch there is on the Intel render engine through /dev/gpu0 (docs/graphics/intel-render-design.md, "The
 * first experiment"): one MI_STORE_DWORD_IMM into a buffer of this program, waited for through a syncobj, read
 * back. The buffer is filled with a poison first; its value is printed before and after. It ends with
 * "gpurender: PASS" or "gpurender: FAIL ...", which says whether the store happened and whether the engine
 * reported the batch finished; without an Intel render device it says so.
 *   gpurender        on the render engine
 *   gpurender copy   the same on the copy engine */
#include "c3os.h"
#include "c3sys.h"
#include "gpu_abi.h"
#include "sandbox.h"

__attribute__((section(".note.c3os"), used, aligned(4)))
static const struct {
    uint32_t namesz, descsz, type;
    char name[8];
    struct sbx_manifest manifest;
} note = { 5, 16, SBX_NOTE_TYPE, SBX_NOTE_OWNER, { SBX_MANIFEST_VERSION, 16, SBX_BIT(SBX_GPU), 0, 0 } };

enum { NR_openat = 56, NR_ioctl = 29, NR_mmap = 222 };
#define PAGE        4096
#define O_RDWR_     2

#define BATCH_AT    0x100000ull             /* GPU addresses of this program's choice */
#define TARGET_AT   0x200000ull             /* an IGD_RENDER_TEST build stores there, whatever the batch says */
#define POISON      0xdeadbeefu
#define VALUE       0x5e2005e2u
#define MI_STORE_DWORD_IMM  0x10000002u     /* address low, high, value */
#define MI_BATCH_BUFFER_END 0x05000000u

static long ioc(long fd, uint32_t req, void *arg) { return SC3(NR_ioctl, fd, req, arg); }

/* What is in memory, not in the CPU's cache: the GPU writes it. Also pushes what the CPU wrote out to memory. */
static uint32_t in_memory(uint32_t *at)
{
#ifdef __x86_64__                               /* the only machines with this GPU */
    __asm__ volatile("mfence; clflush (%0); mfence" : : "r"(at) : "memory");
#endif
    return *(volatile uint32_t *)at;
}

static int fail(const char *what, long error)
{
    printf("gpurender: FAIL, %s (%ld)\n", what, error);
    return 1;
}

/* A buffer of one page, mapped write-back */
static uint32_t *buffer(long fd, uint32_t *handle)
{
    struct drm_i915_gem_create c = { .size = PAGE };
    if (ioc(fd, DRM_IOCTL_I915_GEM_CREATE, &c)) return NULL;
    struct drm_i915_gem_mmap_offset m = { .handle = c.handle, .flags = I915_MMAP_OFFSET_WB };
    if (ioc(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m)) return NULL;
    long at = c3_syscall(NR_mmap, 0, PAGE, 3 /* read, write */, 1 /* shared */, fd, (long)m.offset);
    *handle = c.handle;
    return at > 0 ? (uint32_t *)at : NULL;
}

int main(int argc, char **argv)
{
    bool copy = argc > 1 && !strcmp(argv[1], "copy");
    long fd = SC4(NR_openat, -100, "/dev/gpu0", O_RDWR_, 0);
    if (fd < 0) {
        printf("gpurender: no /dev/gpu0 (%ld): nothing tried\n", fd);
        return 2;
    }
    char name[16] = { 0 };
    struct drm_version v = { .name_len = sizeof(name) - 1, .name = (uintptr_t)name };
    if (ioc(fd, DRM_IOCTL_VERSION, &v) || strcmp(name, "i915")) {
        printf("gpurender: /dev/gpu0 is %s, not the Intel driver: nothing tried\n", name);
        return 2;
    }

    uint32_t handle[2];
    uint32_t *batch = buffer(fd, &handle[1]), *target = buffer(fd, &handle[0]);
    if (!batch || !target) return fail("cannot make the buffers", 0);
    *target = POISON;
    uint32_t before = in_memory(target);
    batch[0] = MI_STORE_DWORD_IMM;
    batch[1] = (uint32_t)TARGET_AT;
    batch[2] = (uint32_t)(TARGET_AT >> 32);
    batch[3] = VALUE;
    batch[4] = MI_BATCH_BUFFER_END;

    struct drm_syncobj_create s = { 0 };
    long r = ioc(fd, DRM_IOCTL_SYNCOBJ_CREATE, &s);
    if (r) return fail("cannot make a syncobj", r);
    struct drm_i915_gem_exec_fence fence = { .handle = s.handle, .flags = I915_EXEC_FENCE_SIGNAL };
    struct drm_i915_gem_exec_object2 obj[2] = {
        { .handle = handle[0], .offset = TARGET_AT, .flags = EXEC_OBJECT_PINNED | EXEC_OBJECT_WRITE },
        { .handle = handle[1], .offset = BATCH_AT, .flags = EXEC_OBJECT_PINNED },       /* the batch comes last */
    };
    struct drm_i915_gem_execbuffer2 eb = {
        .buffers_ptr = (uintptr_t)obj, .buffer_count = 2,
        .flags = (copy ? I915_EXEC_BLT : I915_EXEC_RENDER) | I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT |
                 I915_EXEC_FENCE_ARRAY,
        .cliprects_ptr = (uintptr_t)&fence, .num_cliprects = 1,
    };
    printf("gpurender: submitting one store on the %s engine; the kernel log shows each step\n",
           copy ? "copy" : "render");
    printf("gpurender: before, the target holds 0x%x\n", before);
    if (before != POISON) return fail("the target does not hold the poison", before);
    r = ioc(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &eb);
    if (r) return fail("EXECBUFFER2 refused", r);

    int64_t until[2] = { 0, 0 };
    SC2(113 /* clock_gettime */, 1 /* CLOCK_MONOTONIC */, until);
    struct drm_syncobj_wait w = { .handles = (uintptr_t)&s.handle, .count_handles = 1,
                                  .timeout_nsec = (until[0] + 10) * 1000000000ll };
    long waited = ioc(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
    struct drm_i915_reset_stats stats = { 0 };
    ioc(fd, DRM_IOCTL_I915_GET_RESET_STATS, &stats);
    uint32_t got = in_memory(target);
    printf("gpurender: after, the fence %s, hung batches %u, the target holds 0x%x\n",
           waited ? "did not signal" : "signalled", stats.batch_active, got);
    if (waited) return fail("no fence", waited);
    if (got == POISON) return fail("nothing was stored", got);
    if (got != VALUE) return fail("a wrong value was stored", got);
    if (stats.batch_active)
        return fail("the store happened, but the engine did not report the batch finished: see the kernel log", got);
    printf("gpurender: PASS\n");
    return 0;
}
