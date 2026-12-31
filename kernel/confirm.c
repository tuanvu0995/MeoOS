/* confirm_ask() (include/confirm.h): the drawing is the splash's (gui/splash.c), the keys come straight from
 * the keyboard drivers (vinput_grab()).
 *
 * The question runs in the caller's task, inside a no-kill section: a caller that is told to end (a dropped SSH
 * link, kernel/sched.c) takes that as the answer "no", and always gives the screen and the keyboard back. */
#include "kernel.h"
#include "confirm.h"
#include "splash.h"
#include "vinput.h"

#define QUIET_MS    1000        /* no key down for this long before a key counts */
#define DESK_MS     2000        /* the desktop's dialog has this long to appear */
#define KEY_Y       21          /* evdev: the key labelled Y on a US keyboard */

static struct {
    bool busy;
    volatile bool armed;
    volatile uint64_t last_key;     /* when a key last went down or was seen down */
    volatile uint16_t key;          /* the first key that counted, 0 = none yet */
} q;

static uint64_t now_ms(void) { return platform_time_us() / 1000; }

/* Interrupt context or interrupts off: keep the key and nothing else */
static void pressed(uint16_t code)
{
    if (!q.armed) q.last_key = now_ms();
    else if (!q.key) q.key = code;
}

static enum confirm_result wait_for_key(const char *title, const char *const *lines, int nlines, uint32_t timeout_ms,
                                        bool (*abandoned)(void *arg), void *arg)
{
    uint64_t end = now_ms() + timeout_ms, drawn = 0;
    bool shown_armed = false, desk = gui_confirm_show != NULL;
    q.key = 0;
    q.armed = false;
    q.last_key = now_ms();
    uint64_t start = now_ms();
    for (uint64_t now; (now = now_ms()) < end; task_sleep(20)) {
        if (task_kill_pending() || (abandoned && abandoned(arg))) return CONFIRM_CANCEL;
        vinput_pump();                              /* for a device without an interrupt */
        if (q.key) return q.key == KEY_Y ? CONFIRM_ACCEPT : CONFIRM_CANCEL;
        if (desk && drawn && !gui_confirm_drawn() && now - start >= DESK_MS) {    /* it shows nothing */
            gui_confirm_close();
            desk = false;
            drawn = 0;
            q.armed = false;
        }
        if (desk && !gui_confirm_drawn()) q.last_key = now;         /* no key counts before it is on screen */
        if (!q.armed) {
            if (vinput_key_down()) q.last_key = now;
            else if (now - q.last_key >= QUIET_MS) q.armed = true;
        }
        /* each second for the time left, and over whatever was printed meanwhile */
        if (!drawn || now - drawn >= 1000 || q.armed != shown_armed) {
            drawn = now;
            shown_armed = q.armed;
            uint32_t left = (uint32_t)((end - now) / 1000);
            if (desk && !gui_confirm_show(title, lines, nlines, left, shown_armed)) {
                desk = false;                       /* locked, or no display server: the splash */
                q.armed = false;
            }
            if (!desk && !splash_prompt_show(title, lines, nlines, left, shown_armed))
                return CONFIRM_UNABLE;              /* no screen, or the machine is going down */
        }
    }
    return CONFIRM_TIMEOUT;
}

enum confirm_result confirm_ask(const char *title, const char *const *lines, int nlines, uint32_t timeout_ms,
                                bool (*abandoned)(void *arg), void *arg)
{
    if (!vinput_keyboards()) return CONFIRM_UNABLE;
    if (__atomic_exchange_n(&q.busy, true, __ATOMIC_SEQ_CST)) return CONFIRM_UNABLE;
    task_nokill_enter();
    q.armed = false;
    q.last_key = now_ms();
    vinput_grab(pressed);
    enum confirm_result res = wait_for_key(title, lines, nlines, timeout_ms, abandoned, arg);
    vinput_grab(NULL);
    if (gui_confirm_close) gui_confirm_close();
    splash_prompt_end();
    gui_redraw();
    q.busy = false;
    task_nokill_leave();
    return res;
}
