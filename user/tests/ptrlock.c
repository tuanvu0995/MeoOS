/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app.
 *
 * ptrlock: the pointer lock (include/win.h, win_set_pointer_lock; tests/cases/55_pointer_lock.py). A window at
 * 100,100 asks for the lock at once (refused: no click yet), then again after the first click in it, and prints
 * the moves it is sent until the system ends the lock or 20 s have passed. */
#include "c3os.h"
#include "c3sys.h"
#include "win.h"
#include "gfx.h"

int main(void)
{
    struct win_opts o = { .size = sizeof(o), .title = "ptrlock", .x = 100, .y = 100, .w = 320, .h = 200 };
    int id = win_create_ex(&o);
    struct gfx_surface s;
    if (id < 0 || win_surface(id, &s)) { printf("ptrlock: no window\n"); return 1; }
    gfx_clear(&s, 0x305070);
    win_present(id);
    printf("ptrlock: without a click %d\n", win_set_pointer_lock(id, 1));
    long dx = 0, dy = 0;
    int events = 0;
    bool locked = false;
    uint64_t end = micros() + 20000000;
    struct win_event ev;
    while (micros() < end) {
        int r = win_wait(id, &ev, 200);
        if (r < 0) return 1;
        if (r == 0) continue;
        if (ev.type == WIN_EV_MOUSE_DOWN && !locked) {
            int got = win_set_pointer_lock(id, 1);
            locked = got == 0;
            printf("ptrlock: after a click %d\n", got);
        } else if (ev.type == WIN_EV_RAW_MOTION) {
            dx += ev.x; dy += ev.y; events++;
        } else if (ev.type == WIN_EV_MOUSE_MOVE && locked) {
            printf("ptrlock: a pointer move while locked\n");
        } else if (ev.type == WIN_EV_POINTER_LOCK && ev.down == 0) {
            printf("ptrlock: ended, moved %ld %ld in %d events\n", dx, dy, events);
            break;
        }
    }
    win_close(id);
    return 0;
}
