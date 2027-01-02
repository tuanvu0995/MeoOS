/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * wintest: the window system calls behind win_create_ex and its companions (docs/graphics/gui.md, "Windows with
 * options"), seen from a process. It needs a display.
 *   wintest                checks that need no hands: refused options, bad pointers, ids of others,
 *                          the focus of a WIN_F_NO_FOCUS window, the per-app limit, get_rect, resize
 *   wintest hold           open a window, print its id and wait until the window is asked to close
 *   wintest other <id>     the calls on a window of another process: all refused
 *   wintest drag           a frameless window that moves with the left button; prints the events
 *   wintest chips          a framed window, two without a chip and a frameless one; prints the events
 *   wintest scale          a window smaller than a resize allows gets new pixels at another interface size
 * A window that gets WIN_EV_CLOSE is closed; the last three end when none of their windows is left. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "win.h"
#include "session_syscall.h"
#include "settings.h"

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

#define KERNEL_ADDR KERNEL_ADDRESS
#define UNMAPPED    0x1000ul

static struct win_opts options(const char *title, uint32_t flags)
{
    return (struct win_opts){ .size = sizeof(struct win_opts), .flags = flags, .title = title,
                              .x = WIN_POS_AUTO, .y = WIN_POS_AUTO, .w = 160, .h = 100 };
}

static int open_window(const char *title, uint32_t flags, int x, int y, uint32_t rgb)
{
    struct win_opts o = options(title, flags);
    o.x = x; o.y = y;
    int id = win_create_ex(&o);
    struct gfx_surface s;
    if (id >= 0 && !win_surface(id, &s)) { gfx_clear(&s, rgb); win_present(id); }
    return id;
}

/* The raw call, so that the error number is seen. A window it did open is closed again. */
static long raw_create(const void *opts, void *out)
{
    struct c3_surface s;
    long r = SC2(C3_win_create_ex, opts, out ? out : &s);
    if (r >= 0) SC1(C3_win_close, r);
    return r;
}

static bool times_ok = true;            /* every event read had a time of the monotonic clock, not a later one */

/* Is there a WIN_EV_FOCUS with this value among what waits for the window? The queue is emptied. */
static bool saw_focus(int id, int down)
{
    struct win_event ev;
    bool seen = false;
    while (win_wait(id, &ev, 100) == 1) {
        if (ev.type == WIN_EV_FOCUS && ev.down == down) seen = true;
        if (!ev.time_us || ev.time_us > micros()) times_ok = false;
    }
    return seen;
}

static void check_options(void)
{
    union { struct win_opts o; uint8_t raw[WIN_OPTS_MAX + 8]; } u;
    memset(&u, 0, sizeof(u));
    u.o = options("wintest", 0);
    u.o.size = WIN_OPTS_MIN - 1;
    CHECK("size below the first version", raw_create(&u.o, NULL) == -C3_EINVAL);
    u.o.size = WIN_OPTS_MAX + 1;
    CHECK("size above the limit", raw_create(&u.o, NULL) == -C3_EINVAL);
    u.o.size = 0xFFFFFFFFu;
    CHECK("size of all ones", raw_create(&u.o, NULL) == -C3_EINVAL);
    u.o.size = sizeof(u.o);
    u.o.flags = 1u << 31;
    CHECK("unknown flag", raw_create(&u.o, NULL) == -C3_EINVAL);
    u.o.flags = 0;
    u.o.size = sizeof(u.o) + 8;
    u.raw[sizeof(u.o) + 7] = 1;
    CHECK("an option of a newer version is set", raw_create(&u.o, NULL) == -C3_EINVAL);
    u.raw[sizeof(u.o) + 7] = 0;
    CHECK("a longer struct with a zero tail", raw_create(&u.o, NULL) >= 0);
}

static void check_pointers(void)
{
    struct win_opts o = options("wintest", 0);
    CHECK("options from NULL", raw_create(NULL, NULL) == -C3_EFAULT);
    CHECK("options from an unmapped address", raw_create((void *)UNMAPPED, NULL) == -C3_EFAULT);
    CHECK("options from kernel memory", raw_create((void *)KERNEL_ADDR, NULL) == -C3_EFAULT);
    CHECK("options from the last bytes of the address space", raw_create((void *)~0ul, NULL) == -C3_EFAULT);

    char *page = (char *)SC5(SYS_mmap, 0, 8192, 3, 0x22, -1);
    bool have = (long)page > 0 && SC2(SYS_munmap, page + 4096, 4096) == 0;
    CHECK("test page", have);
    if (have) {
        struct win_opts *edge = (struct win_opts *)(void *)(page + 4096 - sizeof(o));
        *edge = o;
        edge->size = sizeof(o) + 8;             /* the tail it announces is not mapped */
        CHECK("options that end in an unmapped page", raw_create(edge, NULL) == -C3_EFAULT);
        memset(page + 4096 - 16, 'x', 16);      /* a title that runs off the end of the mapping */
        o.title = page + 4096 - 16;
        CHECK("unterminated title", raw_create(&o, NULL) == -C3_EFAULT);
    }
    o.title = (const char *)KERNEL_ADDR;
    CHECK("title in kernel memory", raw_create(&o, NULL) == -C3_EFAULT);
    o = options("wintest: a title that is far longer than the sixty-four bytes the kernel copies of it", 0);
    CHECK("a long title is cut, not refused", raw_create(&o, NULL) >= 0);
    CHECK("surface written to NULL-like memory", raw_create(&o, (void *)UNMAPPED) == -C3_EFAULT);
    CHECK("surface written to kernel memory", raw_create(&o, (void *)KERNEL_ADDR) == -C3_EFAULT);

    int id = open_window("wintest", 0, WIN_POS_AUTO, WIN_POS_AUTO, 0x808080);
    CHECK("window for get_rect", id >= 0);
    if (id < 0) return;
    CHECK("get_rect to NULL", SC3(C3_win_ctl, id, 5, 0) == -C3_EFAULT);
    CHECK("get_rect to kernel memory", SC3(C3_win_ctl, id, 5, KERNEL_ADDR) == -C3_EFAULT);
    CHECK("unknown operation", SC2(C3_win_ctl, id, 99) == -C3_EINVAL);
    win_close(id);
}

/* The calls of this program's windows must be refused for an id it does not own */
static void check_foreign(int id)
{
    struct win_rect r;
    struct c3_surface s;
    CHECK("get_rect of a foreign id", SC3(C3_win_ctl, id, 5, &r) == -C3_ENOENT);
    CHECK("resize of a foreign id", SC4(C3_win_ctl, id, 4, 300, 200) == -C3_ENOENT);
    CHECK("begin_move of a foreign id", SC2(C3_win_ctl, id, 3) == -C3_ENOENT);
    CHECK("surface of a foreign id", SC2(C3_win_surface, id, &s) == -C3_ENOENT);
    CHECK("raise of a foreign id", SC2(C3_win_ctl, id, 9) == -C3_ENOENT);
    CHECK("close of a foreign id", SC1(C3_win_close, id) == -C3_ENOENT);
    CHECK("wait_any on a foreign id", SC3(C3_win_wait_any, &id, 1, 0) == -C3_ENOENT);
}

static void check_wait_any(void)
{
    int id = open_window("wintest", 0, WIN_POS_AUTO, WIN_POS_AUTO, 0x808080);
    CHECK("window for wait_any", id >= 0);
    if (id < 0) return;
    int two[2] = { id, id }, gone[2] = { 0x7FFFFFF0, 0x7FFFFFF0 };
    CHECK("wait_any: an id listed twice", win_wait_any(two, 2, 0) == -1);
    CHECK("wait_any: an unknown id listed twice", win_wait_any(gone, 2, 0) == -1);
    CHECK("wait_any: no ids", win_wait_any(two, 0, 0) == -1 && win_wait_any(NULL, 1, 0) == -1);
    CHECK("wait_any: a count of 0 or above the largest", SC3(C3_win_wait_any, two, 0, 0) == -C3_EINVAL && SC3(C3_win_wait_any, two, WIN_WAIT_ANY_MAX + 1, 0) == -C3_EINVAL);
    CHECK("wait_any: ids from kernel memory", SC3(C3_win_wait_any, KERNEL_ADDR, 1, 0) == -C3_EFAULT);
    struct win_event ev;
    while (win_wait(id, &ev, 100) == 1) {}
    CHECK("wait_any: times out", win_wait_any(&id, 1, 100) == 0);
    win_close(id);
    CHECK("wait_any: a closed window is named as gone", win_wait_any(&id, 1, 0) == id);
}

static void check_focus(void)
{
    int a = open_window("wintest A", 0, 100, 100, 0x4080C0);
    CHECK("window A has the focus", a >= 0 && saw_focus(a, 1));
    int b = open_window("wintest B", WIN_F_NO_FOCUS, 140, 140, 0xC08040);
    CHECK("window B opens", b >= 0);
    CHECK("B gets no focus", !saw_focus(b, 1));
    CHECK("events carry the time they were sent", times_ok);
    CHECK("A keeps the focus", !saw_focus(a, 0));
    win_close(b);
    win_close(a);
}

/* win_raise through the C library. The test signs in on screen first; without that every raise is refused. */
static void check_raise(void)
{
    bool active = SESSION_STATE(SC0(C3_session_state)) == 1;    /* SESSION_ACTIVE (session.h is the kernel's) */
    int want = active ? 0 : WIN_ERR_PERM;
    printf("  session %s\n", active ? "active" : "not active");
    int a = open_window("wintest A", 0, 80, 80, 0x2080C0), b = open_window("wintest B", 0, 140, 140, 0xC08040);
    CHECK("two windows open", a >= 0 && b >= 0);
    saw_focus(a, 0);
    CHECK("raise of an own window with the focus", win_raise(a) == want && saw_focus(a, 1) == !want);
    win_close(a);
    win_close(b);
    int c = open_window("wintest C", WIN_F_NO_FOCUS, 80, 80, 0x208020);
    CHECK("raise without the focus is refused", c >= 0 && win_raise(c) == WIN_ERR_PERM && !saw_focus(c, 1));
    win_close(c);
    CHECK("raise of a window that is gone", win_raise(c) == -1);
}

/* More windows than the first piece of the process's table holds, and no fixed number after which one is refused */
static void check_many(void)
{
    struct win_opts o = options("wintest many", WIN_F_NO_CHIP);
    struct c3_surface s;
    long ids[40];
    int n = 0;
    while (n < 40 && (ids[n] = SC2(C3_win_create_ex, &o, &s)) >= 0) n++;
    CHECK("40 windows for one process", n == 40);
    int any[40];
    for (int i = 0; i < n; i++) any[i] = (int)ids[i];
    CHECK("... and it waits for any of them", n == 40 && SC3(C3_win_wait_any, any, n, 0) >= 0);
    for (int i = 0; i < n; i++) SC1(C3_win_close, ids[i]);
}

static void check_geometry(void)
{
    struct win_rect r;
    int id = open_window("wintest", WIN_F_FRAMELESS, -5000, -5000, 0x208020);
    CHECK("frameless window placed off the screen", id >= 0);
    if (id < 0) return;
    CHECK("... is moved onto it", !win_get_rect(id, &r) && r.x == 0 && r.y > 0 && r.w == 160 && r.h == 100);
    CHECK("begin_move without a button", win_begin_move(id) == -1 && SC2(C3_win_ctl, id, 3) == -C3_EINVAL);
    CHECK("resize below the minimum", !win_resize(id, 1, 1) && !win_get_rect(id, &r) && r.w == 80 && r.h == 40);
    CHECK("resize above the screen", !win_resize(id, 1 << 30, 1 << 30) && !win_get_rect(id, &r) && r.x == 0 && r.y > 0);
    struct gfx_surface g;
    CHECK("resize, then the new surface at once", !win_resize(id, 200, 120) && !win_surface(id, &g) && g.w == 200 && g.h == 120);
    if (g.w == 200 && g.h == 120) { gfx_clear(&g, 0x802080); win_present(id); }
    struct win_event ev;
    bool resized = false;
    while (win_wait(id, &ev, 100) == 1)
        if (ev.type == WIN_EV_RESIZE && ev.x == 200 && ev.y == 120) resized = true;
    CHECK("WIN_EV_RESIZE with the new size", resized);
    win_close(id);
    CHECK("get_rect of a closed window", win_get_rect(id, &r) == -1);
}

static int run_checks(void)
{
    check_options();
    check_pointers();
    check_foreign(0x7FFFFFFF);
    check_focus();
    check_raise();
    check_wait_any();
    check_many();
    check_geometry();
    printf(bad ? "wintest: %d FAILED\n" : "wintest: all ok\n", bad);
    return bad ? 1 : 0;
}

/* Print the events of n windows and close those that are asked to, until none is left; a left press starts a
 * move where drag is set */
static void watch(int *ids, int n, bool drag)
{
    struct win_event ev;
    for (int open = n; open;) {
        for (int i = 0; i < n; i++) {
            if (ids[i] < 0 || win_wait(ids[i], &ev, 20) != 1 || ev.type == WIN_EV_MOUSE_MOVE) continue;
            printf("wintest: window %d event %d at %d,%d\n", ids[i], ev.type, (int)ev.x, (int)ev.y);
            if (drag && ev.type == WIN_EV_MOUSE_DOWN && ev.button == 1)
                printf("wintest: begin_move %d\n", win_begin_move(ids[i]));
            if (ev.type == WIN_EV_CLOSE) {
                win_close(ids[i]);
                ids[i] = -1;
                open--;
            }
        }
    }
}

/* A thin, narrow panel is smaller than the smallest size a resize allows. It still has to get a buffer of the new
 * size when the interface size changes, or its old pixels are stretched. 90 % applies on a screen of any size. */
static void check_scale(void)
{
    struct win_opts o = options("wintest scale", WIN_F_FRAMELESS | WIN_F_FLOATING | WIN_F_REAL_PIXELS);
    o.w = 60; o.h = 28;
    int before = setting_get_int("ui.scale", 100);
    CHECK("the interface size is set to 100 %", !setting_set_int("ui.scale", 100));
    sleep_ms(1000);
    int id = win_create_ex(&o);
    struct gfx_surface g;
    CHECK("a 60 x 28 window", id >= 0 && !win_surface(id, &g) && g.w == 60 && g.h == 28);
    if (id < 0) return;
    CHECK("the interface size is set to 90 %", !setting_set_int("ui.scale", 90));
    struct win_event ev;
    bool told = false;
    while (!told && win_wait(id, &ev, 10000) == 1)
        told = ev.type == WIN_EV_SCALE && ev.key == 90;
    CHECK("WIN_EV_SCALE", told);
    CHECK("... and a surface of the new size", !win_surface(id, &g) && g.scale == 90 && g.w == gfx_px(60, 90) && g.h == gfx_px(28, 90));
    win_close(id);
    setting_set_int("ui.scale", before);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "other") && argc > 2) {
        check_foreign(atoi(argv[2]));
        printf(bad ? "wintest: %d FAILED\n" : "wintest: all ok\n", bad);
        return bad ? 1 : 0;
    }
    if (!strcmp(mode, "scale")) {
        check_scale();
        printf(bad ? "wintest: %d FAILED\n" : "wintest: all ok\n", bad);
        return bad ? 1 : 0;
    }
    if (!strcmp(mode, "hold")) {
        int id = open_window("wintest hold", 0, 100, 100, 0x808080);
        if (id < 0) return 1;
        printf("wintest: holding window %d\n", id);
        watch(&id, 1, false);
        return 0;
    }
    if (!strcmp(mode, "drag")) {
        int id = open_window("wintest drag", WIN_F_FRAMELESS, 200, 200, 0xF0E080);
        if (id < 0) return 1;
        watch(&id, 1, true);
        return 0;
    }
    if (!strcmp(mode, "chips")) {
        int ids[4] = {
            open_window("wintest framed", 0, 60, 80, 0x8080C0),
            open_window("wintest nochip 1", WIN_F_NO_CHIP, 260, 120, 0xC08080),
            open_window("wintest nochip 2", WIN_F_NO_CHIP, 460, 160, 0x80C080),
            open_window("wintest frameless", WIN_F_FRAMELESS | WIN_F_NO_CHIP, 300, 360, 0xF0E080),
        };
        for (int i = 0; i < 4; i++) if (ids[i] < 0) return 1;
        watch(ids, 4, true);
        return 0;
    }
    return run_checks();
}
