/* TEST PROGRAM (make TESTS=1, tools/gpu-window-test.py): a window that shows buffers of the GPU (include/win.h,
 * win_gpu_attach; docs/graphics/gpu-window-buffers.md). Needs the driver tests/kmod/fakegpu/share.c. It draws with the CPU
 * into buffers of /dev/gpu0 and says "gpuwintest: step N" when the screen should show what the script looks for;
 * it goes on when the file /tmp/gpuwin.N is there.
 *   gpuwintest          the steps
 *   gpuwintest flip     a window with two buffers of its own swaps them 200 times; needs no driver
 *   gpuwintest none     without such a driver: every call is refused and the window goes on as ever */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"
#include "win.h"
#include "../../tests/kmod/fakegpu/fakegpu.h"

enum { NR_openat = 56, NR_close = 57, NR_ioctl = 29, NR_mmap = 222, NR_nanosleep = 101 };
enum { W = 400, H = 300, PW = 320, PH = 200, STRIDE = 1344, OFFSET = 4096 + 64 };     /* rows that cross pages */

static int failed;
static void check(const char *what, bool ok, long value)
{
    printf("  %s %s", ok ? "ok  " : "FAIL", what);
    if (!ok) printf(" (%ld)", value);
    printf("\n");
    failed += !ok;
}

static void step(int n)
{
    char path[] = "/tmp/gpuwin.0";
    path[sizeof(path) - 2] = (char)('0' + n);
    printf("gpuwintest: step %d\n", n);
    for (;;) {
        long fd = SC4(NR_openat, -100, path, 0, 0);
        if (fd >= 0) { SC1(NR_close, fd); return; }
        int64_t t[2] = { 0, 50000000 };
        SC2(NR_nanosleep, t, 0);
    }
}

static long gpu;
static struct buffer { uint32_t handle; int fd; uint32_t *px; } buf[3];

static bool buffer_new(struct buffer *b, uint32_t rgb)
{
    struct fakegpu_new n = { .pages = (OFFSET + STRIDE * PH + 4095) / 4096 };
    if (SC3(NR_ioctl, gpu, FAKEGPU_NEW, &n)) return false;
    struct drm_prime_handle h = { .handle = n.handle, .flags = DRM_RDWR | DRM_CLOEXEC, .fd = -1 };
    if (SC3(NR_ioctl, gpu, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h)) return false;
    long at = c3_syscall(NR_mmap, 0, n.pages * 4096l, 3, 1 /* MAP_SHARED */, h.fd, 0);
    if (at <= 0) return false;
    *b = (struct buffer){ .handle = n.handle, .fd = h.fd, .px = (uint32_t *)at };
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < STRIDE / 4; x++)
            b->px[OFFSET / 4 + y * (STRIDE / 4) + x] = x >= PW ? 0xff00ff : y < 8 ? 0xffffff : rgb;   /* a white top edge */
    return true;
}

/* A sync file that signals after 'ms' */
static int fence(const struct buffer *b, uint32_t ms, uint32_t fails)
{
    struct drm_syncobj_create c = { 0, 0 };
    if (SC3(NR_ioctl, gpu, DRM_IOCTL_SYNCOBJ_CREATE, &c)) return -1;
    struct fakegpu_timed t = { .handle = b->handle, .syncobj = c.handle, .ms = ms, .fails = fails };
    struct drm_syncobj_handle h = { .handle = c.handle, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1 };
    bool ok = !SC3(NR_ioctl, gpu, FAKEGPU_TIMED, &t) && !SC3(NR_ioctl, gpu, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h);
    SC3(NR_ioctl, gpu, DRM_IOCTL_SYNCOBJ_DESTROY, &c);
    return ok ? h.fd : -1;
}

static struct win_gpu_buffer described(int fd)
{
    return (struct win_gpu_buffer){ .fd = fd, .format = WIN_GPU_XRGB8888, .offset = OFFSET, .w = PW, .h = PH, .stride = STRIDE };
}

static struct win_gpu_frame whole(int slot, int fence_fd)
{
    return (struct win_gpu_frame){ .slot = slot, .fence_fd = fence_fd, .x = 40, .y = 50, .changed = { 0, 0, PW, PH } };
}

/* Wait for the answer of a request and say which it was: the event's button */
static int answer(int id, int serial)
{
    struct win_event ev;
    for (int i = 0; i < 40; i++)
        while (win_wait(id, &ev, 100) == 1)
            if (ev.type == WIN_EV_FRAME && (int)ev.key == serial) return ev.down;
    return -1;
}

static bool shown(int id, int serial)
{
    int r = serial > 0 ? answer(id, serial) : -1;
    return r > 0 && r != WIN_FRAME_NOT_SHOWN;
}

static void fill(int id, uint32_t rgb)
{
    struct gfx_surface s;
    if (!win_surface(id, &s)) gfx_clear(&s, rgb);
}

static int flips(int id)
{
    struct gfx_surface s;
    int gen = win_buffer_add(id, &s), shows = 0;
    for (int i = 0; i < 200 && gen > 0; i++) {
        gfx_clear(&s, i & 1 ? 0x20a040 : 0x2040c0);
        shows += shown(id, win_flip(id, gen, 0, 0, W, H));
        gen = win_back(id, &s);
    }
    check("a window swaps its two buffers", gen > 0 && shows > 190, gen > 0 ? shows : gen);
    return failed != 0;
}

int main(int argc, char **argv)
{
    int id = win_create("gpuwintest", W, H);
    if (id < 0) return 1;
    fill(id, 0xc02020);
    win_present(id);
    if (argc > 1 && !strcmp(argv[1], "flip")) return flips(id);
    gpu = SC4(NR_openat, -100, "/dev/gpu0", 2, 0);
    if (argc > 1 && !strcmp(argv[1], "none")) {
        struct win_gpu_buffer b = described(0);
        int r = win_gpu_attach(id, &b);
        check("a window without such a GPU refuses buffers", r == -C3_ENODEV || r == -C3_EINVAL, r);
        check("and has nothing to let go of", !win_gpu_detach(id, -1), 0);
        step(0);
        return failed != 0;
    }
    if (gpu < 0 || !buffer_new(&buf[0], 0x20a040) || !buffer_new(&buf[1], 0x2040c0) || !buffer_new(&buf[2], 0xd0b020)) {
        puts("gpuwintest: no GPU buffers that can be shared");
        return 1;
    }

    struct win_gpu_buffer b = described(buf[0].fd);
    b.stride = STRIDE + 4;
    int r = win_gpu_attach(id, &b);
    check("a stride that is not a multiple of 64 is refused", r == -C3_EINVAL, r);
    b = described(buf[0].fd);
    b.h = 1 << 30;
    r = win_gpu_attach(id, &b);
    check("so is a picture larger than the buffer", r == -C3_EINVAL, r);
    b = described(buf[0].fd);
    b.offset = ~0ull - 3;
    r = win_gpu_attach(id, &b);
    check("and an offset that wraps round", r == -C3_EINVAL, r);
    b = described(buf[0].fd);
    b.format++;
    r = win_gpu_attach(id, &b);
    check("another pixel format is not supported", r == -C3_EOPNOTSUPP, r);
    b = described(0);
    r = win_gpu_attach(id, &b);
    check("a descriptor that is no buffer is refused", r == -C3_EINVAL, r);
    int slot[3];
    for (int i = 0; i < 3; i++) {
        b = described(buf[i].fd);
        slot[i] = win_gpu_attach(id, &b);
        check("a buffer is taken", slot[i] >= 0, slot[i]);
    }
    b = described(buf[0].fd);
    r = win_gpu_attach(id, &b);
    check("a fourth too", r >= 0, r);
    r = win_gpu_attach(id, &b);
    check("a fifth has no slot", r == -C3_ENOSPC, r);

    struct win_gpu_frame f = whole(slot[0], -1);
    f.x = W - PW + 1;
    r = win_gpu_present(id, &f);
    check("a picture that leaves the window is refused", r == -C3_EINVAL, r);
    f = whole(7, -1);
    r = win_gpu_present(id, &f);
    check("and a slot that is none", r == -C3_EINVAL, r);
    step(1);                                            /* the window's own pixels */

    f = whole(slot[0], -1);
    f.ncover = 1;
    f.cover[0] = (struct win_rect){ 100, 100, 50, 40 };  /* the window's red shows through there */
    r = win_gpu_present(id, &f);
    check("a finished picture is presented", r > 0, r);
    r = answer(id, r);
    check("and reaches the screen", r > 0 && r != WIN_FRAME_NOT_SHOWN, r);
    step(2);

    f = whole(slot[1], fence(&buf[1], 3000, 0));
    f.cover[0] = (struct win_rect){ 0, 0, 0, 0 };
    int serial = win_gpu_present(id, &f);
    check("a picture the GPU still draws is presented", serial > 0, serial);
    SC1(NR_close, f.fence_fd);
    f = whole(slot[2], -1);
    r = win_gpu_present(id, &f);
    check("another one meanwhile is refused", r == -C3_EBUSY, r);
    step(3);                                            /* the one before is still shown */
    r = answer(id, serial);
    check("it reaches the screen once its fence has signalled", r > 0 && r != WIN_FRAME_NOT_SHOWN, r);
    step(4);

    f = whole(slot[2], fence(&buf[2], 100, 1));
    serial = win_gpu_present(id, &f);
    r = answer(id, serial);
    check("work that failed is answered as not shown", r == WIN_FRAME_NOT_SHOWN, r);
    step(5);                                            /* the one before stays */

    /* a part of it changes, and it moves */
    for (int y = 20; y < 60; y++)
        for (int x = 20; x < 120; x++) buf[2].px[OFFSET / 4 + y * (STRIDE / 4) + x] = 0x101010;
    f = whole(slot[2], -1);
    f.x = 60;
    f.y = 80;
    fill(id, 0xc02020);
    win_present(id);
    r = win_gpu_present(id, &f);
    check("a picture at another place reaches the screen", shown(id, r), r);
    step(6);

    struct gfx_surface s;
    r = win_buffer_add(id, &s);
    check("no second buffer beside GPU buffers", r == WIN_BUF_GONE, r);
    r = win_gpu_detach(id, slot[2]);
    check("its slot is let go of", !r, r);
    r = win_gpu_detach(id, slot[2]);
    check("only once", r == -C3_EINVAL, r);
    step(7);                                            /* the last picture stays */

    f = whole(slot[0], -1);
    r = win_gpu_present(id, &f);
    check("another slot is shown again", shown(id, r), r);
    win_set_resizable(id);
    win_resize(id, W + 40, H + 20);
    struct win_event ev;
    for (int i = 0; i < 20; i++) if (win_wait(id, &ev, 100) == 1 && ev.type == WIN_EV_RESIZE) break;
    r = win_gpu_present(id, &f);
    check("a resize lets go of every slot", r == -C3_EINVAL, r);
    fill(id, 0x707070);
    win_present(id);
    step(8);

    b = described(buf[1].fd);
    slot[1] = win_gpu_attach(id, &b);
    f = whole(slot[1], fence(&buf[1], 4000, 0));
    r = win_gpu_present(id, &f);
    check("a window that closes does not wait for the GPU", r > 0, r);
    printf("gpuwintest: %s\n", failed ? "FAILED" : "all passed");
    return failed != 0;
}
