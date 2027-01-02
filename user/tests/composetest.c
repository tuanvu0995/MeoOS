/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app.
 *
 * A composer that draws with the CPU (docs/graphics/gpu-compositor.md): it tries /dev/compose, the buffers, the lock
 * screen and what happens when a composer goes wrong, without Vulkan. Run by root, on a virtio-gpu with Venus
 * (its output buffers are buffers of /dev/gpu0), or on the test driver tests/kmod/fakegpu/share.c, whose buffers can
 * be shared: then it reads the GPU buffers of other programs where they are, as the real composer does.
 *   composetest run <s>     composes for s seconds, then ends
 *   composetest die         takes a frame and ends without answering
 *   composetest crash       opens /dev/compose, composes a frame and faults
 *   composetest exec <path> composes two frames, then runs <path> as "composetest sleep" with /dev/compose open
 *   composetest sleep       does nothing until it is ended
 *   composetest pages       what a program may do to a mapping of the layer buffer: MADV_DONTNEED, munmap, fork()
 *                           and exit leave the buffer's pages with the buffer (no GPU is needed)
 *   composetest hang        takes a frame and sleeps for ever
 *   composetest animdie     as run, but ends without answering the first frame of a window transition
 *   composetest animslow    as run, but that frame takes 900 ms, and it ends 4 s later
 *   composetest slow <s>    as run, but its third frame takes 900 ms: the CPU takes over and it joins again
 *   composetest garbage <1|2|3|4>   answers with a wrong seq, a handle that is none, a file that is not the
 *                           GPU's, or a buffer that is too small */
#include "c3os.h"
#include "c3sys.h"
#include "compose_abi.h"
#include "gpu_abi.h"
#include "../../tests/kmod/fakegpu/fakegpu.h"

enum { NR_execve = 221, NR_openat = 56, NR_ioctl = 29, NR_mmap = 222, NR_munmap = 215, NR_nanosleep = 101, NR_clock_gettime = 113,
       NR_close = 57, NR_madvise = 233, NR_clone = 220, NR_wait4 = 260, NR_exit_group = 94 };

static long ioc(long fd, uint32_t req, void *arg) { return SC3(NR_ioctl, fd, req, arg); }
static long map(long fd, size_t len, int prot, uint64_t off)
{
    return c3_syscall(NR_mmap, 0, (long)len, prot, 1 /* MAP_SHARED */, fd, (long)off);
}
static void nap(int ms)
{
    int64_t t[2] = { ms / 1000, (ms % 1000) * 1000000ll };
    SC2(NR_nanosleep, t, 0);
}

static int64_t seconds(void)
{
    int64_t t[2] = { 0, 0 };
    SC2(NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, t);
    return t[0];
}

struct output { uint32_t handle, *px; };
static bool fake;               /* the driver is fakegpu */

static struct output output_new(long gpu, uint64_t bytes)
{
    struct output o = { 0, NULL };
    if (fake) {
        struct fakegpu_new n = { .pages = (uint32_t)((bytes + 4095) / 4096) };
        long at = ioc(gpu, FAKEGPU_NEW, &n) ? -1 : map(gpu, n.pages * 4096ul, 3, n.offset);
        if (at > 0) { o.handle = n.handle; o.px = (uint32_t *)at; }
        return o;
    }
    struct drm_virtgpu_resource_create_blob c = { .blob_mem = VIRTGPU_BLOB_MEM_HOST3D,
                                                  .blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE,
                                                  .size = (bytes + 16383) & ~16383ull };
    if (ioc(gpu, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &c)) return o;
    struct drm_virtgpu_map m = { .handle = c.bo_handle };
    if (ioc(gpu, DRM_IOCTL_VIRTGPU_MAP, &m)) return o;
    long at = map(gpu, c.size, 3, m.offset);
    if (at <= 0) return o;
    o.handle = c.bo_handle;
    o.px = (uint32_t *)at;
    return o;
}

/* Buffer 1 as the composer sees it: the uploads from the mapping, then what the frame copies from window
 * buffers (buffers 2 and up), mapped as long as their generation lasts */
static struct { long at; uint32_t generation, bytes; } windows[COMPOSE_WINDOWS_MAX];
static int windows_mapped;              /* so far: tools/gpu-window-test.py looks for the lines about it */

static void mirror(long fd, const struct compose_frame *f, const uint32_t *mapped, uint32_t *own)
{
    for (uint32_t i = 0; i < f->nupload && i < COMPOSE_UPLOAD_MAX; i++) {
        const int32_t *r = f->upload[i];
        for (int y = r[1]; y < r[3]; y++)
            if (y >= 0 && (uint32_t)y < f->rows && r[0] >= 0 && r[2] <= (int32_t)f->width && r[0] < r[2])
                memcpy(own + (size_t)y * f->width + r[0], mapped + (size_t)y * f->width + r[0], (size_t)(r[2] - r[0]) * 4);
    }
    for (int i = 0; i < COMPOSE_WINDOWS_MAX; i++)
        if (windows[i].at && windows[i].generation != f->window_generation[i]) {
            long r = SC2(NR_munmap, windows[i].at, windows[i].bytes);
            if (r) printf("composetest: a window buffer stays mapped (%ld)\n", r);
            windows[i].at = 0;
        }
    for (uint32_t k = 0; k < f->ncopy && k < COMPOSE_COPY_MAX; k++) {
        const struct compose_copy *c = &f->copy[k];
        uint32_t b = c->buffer - 2;
        if (b >= COMPOSE_WINDOWS_MAX || c->generation != f->window_generation[b]) continue;
        if (!windows[b].at) {
            long at = map(fd, c->bytes, 1, COMPOSE_WINDOW_OFFSET(c->buffer, c->generation));
            if (at <= 0) continue;
            if (++windows_mapped % 50 == 0) printf("composetest: %d window buffers mapped\n", windows_mapped);
            windows[b].at = at;
            windows[b].generation = c->generation;
            windows[b].bytes = c->bytes;
        }
        if (c->x < 0 || c->y < 0 || c->w <= 0 || (uint32_t)(c->x + c->w) > f->width || (uint32_t)(c->y + c->h) > f->rows ||
            (uint64_t)(c->src_y + c->h) * (uint64_t)c->src_stride * 4 > windows[b].bytes)
            continue;
        const uint32_t *src = (const uint32_t *)windows[b].at;
        for (int y = 0; y < c->h; y++)
            memcpy(own + (size_t)(c->y + y) * f->width + c->x, src + (size_t)(c->src_y + y) * c->src_stride + c->src_x,
                   (size_t)c->w * 4);
    }
}

/* The programs' GPU buffers of the frame, mapped read-only through the descriptor the kernel hands out */
static struct { uint32_t id; long at; uint64_t bytes; } programs[COMPOSE_GPU_MAX];

static void programs_sweep(const struct compose_frame *f)
{
    for (int i = 0; i < COMPOSE_GPU_MAX; i++) {
        bool live = false;
        for (uint32_t k = 0; k < f->ngpu; k++) live |= f->gpu[k].id == programs[i].id;
        if (programs[i].id && !live) { SC2(NR_munmap, programs[i].at, programs[i].bytes); programs[i].id = 0; }
    }
}

static const uint32_t *program(long fd, const struct compose_frame *f, uint32_t id)
{
    for (uint32_t k = 0; k < f->ngpu; k++) {
        if (f->gpu[k].id != id) continue;
        int i = 0;
        while (i < COMPOSE_GPU_MAX && programs[i].id != id) i++;
        if (i == COMPOSE_GPU_MAX) {
            long buffer = SC3(NR_ioctl, fd, COMPOSE_BUFFER, id);
            long at = buffer < 0 ? -1 : map(buffer, f->gpu[k].bytes, 1, 0);
            if (buffer >= 0) SC1(NR_close, buffer);
            for (i = 0; i < COMPOSE_GPU_MAX && programs[i].id; ) i++;
            if (at <= 0 || i == COMPOSE_GPU_MAX) { SC3(NR_ioctl, fd, COMPOSE_REFUSE, id); return NULL; }
            programs[i].id = id;
            programs[i].at = at;
            programs[i].bytes = f->gpu[k].bytes;
        }
        return (const uint32_t *)programs[i].at + f->gpu[k].offset / 4;
    }
    return NULL;
}

/* The layers, within one rectangle of the screen */
static void compose(long fd, const struct compose_frame *f, const uint32_t *const *buffers, uint32_t *out,
                    const int32_t *area)
{
    for (uint32_t i = 0; i < f->nlayers && i < COMPOSE_LAYERS_MAX; i++) {
        const struct compose_layer *l = &f->layers[i];
        int x0 = area[0], y0 = area[1], x1 = area[2], y1 = area[3];
        if (x0 < l->x) x0 = l->x;
        if (y0 < l->y) y0 = l->y;
        if (x1 > l->x + l->w) x1 = l->x + l->w;
        if (y1 > l->y + l->h) y1 = l->y + l->h;
        if (x0 < l->clip[0]) x0 = l->clip[0];
        if (y0 < l->clip[1]) y0 = l->clip[1];
        if (x1 > l->clip[2]) x1 = l->clip[2];
        if (y1 > l->clip[3]) y1 = l->clip[3];
        const uint32_t *src = l->buffer == 1 || (l->flags & COMPOSE_SCREEN) ? buffers[1] : NULL;
        if (l->buffer >= COMPOSE_GPU_FIRST && !(src = program(fd, f, l->buffer))) continue;
        unsigned a = l->opacity > 255 ? 255 : l->opacity;
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                uint32_t c = l->colour;
                if (l->flags & COMPOSE_SCREEN) c = src[y * (int)f->width + x];
                else if (src) c = src[(l->src_y + (int64_t)(y - l->y) * l->src_h / l->h) * l->src_stride +
                                      l->src_x + (int64_t)(x - l->x) * l->src_w / l->w];
                uint32_t *d = &out[y * f->width + x], r = 0;
                if (a == 255) { *d = c; continue; }
                for (int shift = 0; shift <= 16; shift += 8)       /* gfx mix(): (v + 127) / 255 */
                    r |= (((*d >> shift & 255) * (255 - a) + (c >> shift & 255) * a + 127) / 255) << shift;
                *d = r;
            }
    }
}

/* ---- composetest pages ---- */

#define MAPPED      (64 * 4096)         /* of the layer buffer, which is larger than any screen needs for this */
#define FILL        (32 << 20)          /* memory of the program's own, to take whatever pages are free */
#define PATTERN     0x5ec5a5a5u

static int failures;

static void check(int ok, const char *what)
{
    printf("composetest: %s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

/* 0 in the child; the parent gets the child's pid. A fork(): SIGCHLD and nothing shared. */
static long fork_(void) { return SC5(NR_clone, 17 /* SIGCHLD */, 0, 0, 0, 0); }

/* Touch every page of a mapping, take the pages back, and touch them again */
static long drop_and_touch(volatile const uint32_t *p)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < MAPPED / 4; i += 1024) sum += p[i];
    long r = SC3(NR_madvise, p, MAPPED, 4 /* MADV_DONTNEED */);
    for (size_t i = 0; i < MAPPED / 4; i += 1024) sum += p[i];
    (void)sum;
    return r;
}

/* Would a page of the buffer now be the program's to write? Then the buffer no longer shows what it did. */
static int buffer_whole(long fd)
{
    long mine = c3_syscall(NR_mmap, 0, FILL, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, -1, 0);
    long at = map(fd, MAPPED, 1, COMPOSE_OFFSET(1));
    if (mine <= 0 || at <= 0) return 0;
    for (size_t i = 0; i < FILL / 4; i++) ((uint32_t *)mine)[i] = PATTERN;
    int whole = 1;
    for (size_t i = 0; i < MAPPED / 4; i++) whole &= ((const volatile uint32_t *)at)[i] != PATTERN;
    SC2(NR_munmap, at, MAPPED);
    SC2(NR_munmap, mine, FILL);
    return whole;
}

static int pages(void)
{
    long fd = SC4(NR_openat, -100, "/dev/compose", 2, 0);
    if (fd < 0) { printf("composetest: cannot open /dev/compose: %ld\n", fd); return 1; }

    long at = map(fd, MAPPED, 1, COMPOSE_OFFSET(1));
    if (at <= 0) { puts("composetest: cannot map the layer buffer"); return 1; }
    long r = drop_and_touch((const uint32_t *)at);
    check(r == -22, "MADV_DONTNEED of the buffer is refused: -EINVAL");
    SC2(NR_munmap, at, MAPPED);
    check(buffer_whole(fd), "the buffer is whole after DONTNEED, a touch and munmap");

    /* a child has the mapping too: one does the same and unmaps, one ends with it mapped */
    at = map(fd, MAPPED, 1, COMPOSE_OFFSET(1));
    for (int unmaps = 1; at > 0 && unmaps >= 0; unmaps--) {
        long pid = fork_();
        if (!pid) {
            drop_and_touch((const uint32_t *)at);
            if (unmaps) SC2(NR_munmap, at, MAPPED);
            SC1(NR_exit_group, 0);
        }
        int status = -1;
        check(pid > 0 && SC4(NR_wait4, pid, &status, 0, 0) == pid && !status,
              unmaps ? "a child did the same and unmapped" : "a child did the same and ended with it mapped");
    }
    drop_and_touch((const uint32_t *)at);
    SC1(NR_close, fd);          /* the role ends: the mapping alone keeps the buffer */
    SC2(NR_munmap, at, MAPPED);
    fd = SC4(NR_openat, -100, "/dev/compose", 2, 0);
    check(fd >= 0 && buffer_whole(fd), "the next buffer is whole");
    SC1(NR_close, fd);
    if (!failures) puts("composetest: pages: all passed");
    return failures != 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "run";
    int number = argc > 2 ? atoi(argv[2]) : 5;
    if (!strcmp(mode, "sleep")) for (;;) nap(1000);
    if (!strcmp(mode, "pages")) return pages();
    long gpu = SC4(NR_openat, -100, "/dev/gpu0", 2, 0);
    if (gpu < 0) { printf("composetest: no GPU (%ld)\n", gpu); return 1; }
    struct drm_virtgpu_context_set_param param = { VIRTGPU_CONTEXT_PARAM_CAPSET_ID, VIRTGPU_CAPSET_VENUS };
    struct drm_virtgpu_context_init init = { 1, 0, (uintptr_t)&param };
    if (ioc(gpu, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init)) fake = true;
    long fd = SC4(NR_openat, -100, "/dev/compose", 2, 0);
    if (fd < 0) { printf("composetest: cannot open /dev/compose: %ld\n", fd); return 1; }

    static struct compose_frame f;
    static int32_t before[COMPOSE_DAMAGE_MAX][4];          /* the other buffer has not had these */
    uint32_t nbefore = 0, frames = 0;
    struct output out[2] = { { 0 }, { 0 } };
    const uint32_t *buffers[2] = { NULL, NULL }, *layer = NULL;     /* buffers[1]: the composer's own copy */
    uint32_t generation = 0;
    uint64_t mapped = 0;
    int which = 0;
    int64_t end = seconds() + number;
    bool slowed = false;
    for (;;) {
        if ((!strcmp(mode, "run") || !strcmp(mode, "slow") || !strncmp(mode, "anim", 4)) && seconds() >= end) break;
        long r = ioc(fd, fake ? COMPOSE_WAIT_GPU : COMPOSE_WAIT, &f);
        if (r == -11) continue;                             /* nothing moved */
        if (r) { printf("composetest: WAIT: %ld after %u frames\n", r, frames); return 1; }
        uint64_t bytes = (uint64_t)f.width * f.height * 4;
        if (!buffers[1] || f.generation != generation) {
            if (buffers[1]) { SC2(NR_munmap, layer, mapped); SC2(NR_munmap, buffers[1], mapped); }
            mapped = ((uint64_t)f.width * f.rows * 4 + 4095) & ~4095ull;
            long at = map(fd, mapped, 1, COMPOSE_OFFSET(1));
            if (at <= 0) { printf("composetest: cannot map the layer: %ld\n", at); return 1; }
            layer = (const uint32_t *)at;
            at = c3_syscall(NR_mmap, 0, (long)mapped, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, -1, 0);
            if (at <= 0) { puts("composetest: no memory for the copy of the layer"); return 1; }
            buffers[1] = (const uint32_t *)at;
            generation = f.generation;
        }
        mirror(fd, &f, layer, (uint32_t *)buffers[1]);
        if (fake) programs_sweep(&f);
        if (!out[0].px) {
            out[0] = output_new(gpu, bytes);
            out[1] = output_new(gpu, bytes);
            if (!out[0].px || !out[1].px) { puts("composetest: no output buffers"); return 1; }
        }
        if (!strcmp(mode, "crash") && frames == 1) *(volatile int *)0 = 0;
        if (!strcmp(mode, "exec") && frames == 2 && argc > 2) {
            char *const args[] = { argv[2], (char *)"sleep", NULL }, *const env[] = { NULL };
            SC3(NR_execve, argv[2], args, env);
            puts("composetest: cannot run the other program");
            return 1;
        }
        if (!strcmp(mode, "die")) { puts("composetest: ending with a frame in hand"); return 0; }
        if (!strcmp(mode, "hang")) { puts("composetest: hanging"); for (;;) nap(10000); }
        if (!strcmp(mode, "slow") && frames == 2 && !slowed) { puts("composetest: a slow frame"); slowed = true; nap(900); }
        /* in "composer mode scene" a frame has more than its one layer only while a window moves */
        if (!strcmp(mode, "animdie") && f.nlayers > 1) { puts("composetest: ending during a transition"); return 0; }
        if (!strcmp(mode, "animslow") && f.nlayers > 1 && !slowed) { puts("composetest: a slow transition"); slowed = true; nap(900); end = seconds() + 4; }
        const int32_t all[4] = { 0, 0, (int32_t)f.width, (int32_t)f.height };
        if (frames < 2) compose(fd, &f, buffers, out[which].px, all);
        else {
            for (uint32_t i = 0; i < nbefore; i++) compose(fd, &f, buffers, out[which].px, before[i]);
            for (uint32_t i = 0; i < f.ndamage && i < COMPOSE_DAMAGE_MAX; i++)
                compose(fd, &f, buffers, out[which].px, f.damage[i]);
        }
        nbefore = f.ndamage < COMPOSE_DAMAGE_MAX ? f.ndamage : COMPOSE_DAMAGE_MAX;
        memcpy(before, f.damage, sizeof(before));
        struct compose_done d = { .seq = f.seq, .handle = out[which].handle, .gpu_fd = (int32_t)gpu };
        if (!strcmp(mode, "garbage")) {
            if (number == 1) d.seq += 100;
            if (number == 2) d.handle = 999;
            if (number == 3) d.gpu_fd = 1;
            if (number == 4) d.handle = output_new(gpu, 16384).handle;
        }
        r = ioc(fd, COMPOSE_DONE, &d);
        if (!strcmp(mode, "garbage")) { printf("composetest: DONE answered %ld\n", r); return 0; }
        if (r == -11) continue;                             /* dropped: the CPU has the screen */
        if (r) { printf("composetest: DONE: %ld after %u frames\n", r, frames); return 1; }
        which ^= 1;
        frames++;
    }
    printf("composetest: %u frames composed\n", frames);
    return 0;
}
