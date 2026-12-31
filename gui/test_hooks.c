/* Test hooks for the automated GUI tests (tests/run.sh). Built only with TEST=1 (-DC3OS_TEST); a normal
 * build compiles this file to nothing.
 *
 *   wininfo        one line per window (id, owner pid, geometry, focus, title), the bar buttons, the open popup
 *   uidump [ms]    every piece of text drawn during the next <ms> milliseconds (default 700), with the
 *                  drawing task and position: enough for a test to find a button, tab, list row or menu
 *                  item by its label instead of by hard-coded coordinates
 *   tkill <n>      call the kernel's task_kill() with any number (also negative or huge) and print its result
 *   tessential <pid> <0|1>   call task_set_essential() and print its result
 *   lockhold <ms>  take a kernel lock (an rmutex of its own), hold it for <ms>, release it, print "released"
 *   guihang        open a window and never read its events again (an app that hangs)
 *   tnote <name> <reason>   call crash_note()
 *   trestart       call update_restart(), what the Restart button of Software Update does
 *   guestgap <ms>  make every file chooser wait before its window is put over the asking one
 *   notifytest     post a notification with actions (notify_post_ex, which no program can call) or close one;
 *                  every answer is logged as "[notifytest] id=<id> action=<n>"
 *   privsign begin|end camera|microphone|screen <name> [uid]
 *                  report to the privacy state what nothing in a test machine does (include/privacy.h)
 *   heapdump       every used heap block (owner task or -1 for the kernel, size, address): compare two dumps to
 *                  see what a leak consists of
 */
#ifdef C3OS_TEST
#include "c3os.h"
#include "gfx.h"
#ifdef C3OS_TEST_PROC
#include "proc.h"
#include "c3os_syscall.h"
#endif
#include "notify.h"
#include "privacy.h"
#include "update.h"
#include "reliab.h"
#include "win.h"
#include "ksync.h"
#include <string.h>

void win_test_dump(void);       /* compositor.c */
void win_test_redraw(void);

#define MAX_CAP 400
struct cap { int16_t pid, x, y, w, h, sw, sh; char text[72]; };     /* sw, sh: the surface drawn into */
static struct cap *caps;
static volatile int ncap;
static volatile bool armed;

static void record(int pid, int sw, int sh, int x, int y, int w, int h, const char *str, int n)
{
    if (n > (int)sizeof(caps[0].text) - 1) n = (int)sizeof(caps[0].text) - 1;
    irq_state_t st = arch_irq_save();
    bool dup = false;
    for (int i = 0; i < ncap && !dup; i++)
        dup = caps[i].pid == pid && caps[i].x == x && caps[i].y == y && !strncmp(caps[i].text, str, (size_t)n) && !caps[i].text[n];
    if (!dup && ncap < MAX_CAP) {
        struct cap *c = &caps[ncap];
        c->sw = (int16_t)sw; c->sh = (int16_t)sh;
        c->pid = (int16_t)pid; c->x = (int16_t)x; c->y = (int16_t)y; c->w = (int16_t)w; c->h = (int16_t)h;
        memcpy(c->text, str, (size_t)n); c->text[n] = 0;
        ncap = ncap + 1;
    }
    arch_irq_restore(st);
}

/* text drawn by kernel code (the display server: bar, title bars, menus) */
void test_text_hook(const struct gfx_surface *s, int font, int x, int y, const char *str, int n)
{
    if (!armed || n < 0) return;                   /* an empty string is kept: it marks an empty text input */
    int w = gfx_text_width_n(font, str, n), h = gfx_font_height(font);
    int p = s->scale ? s->scale : 100;                 /* the text is logical, the clip is in real pixels */
    if (gfx_px(x, p) >= s->cx1 || gfx_px(x + w, p) < s->cx0 || gfx_px(y, p) >= s->cy1 || gfx_px(y + h, p) <= s->cy0)
        return;                                        /* clipped away */
    record(current_task->app ? current_task->app : current_task->id, s->w, s->h, x, y, w, h, str, n);
}

#ifdef C3OS_TEST_PROC
/* text drawn by an app in its own process: (x, y, w, h, text, bytes | surface width << 16 | height << 32),
 * already clipped by the caller (gui/gfx.c) */
static long sys_test_text(struct proc *p, const uint64_t *a)
{
    char text[sizeof(caps[0].text)];
    if (!armed) return 0;
    size_t bytes = a[5] & 0xffff;
    size_t n = bytes < sizeof(text) - 1 ? bytes : sizeof(text) - 1;
    if (n && copy_from_user(p, text, a[4], n)) return -C3_EFAULT;
    record(p->pid, (int)(a[5] >> 16 & 0xffff), (int)(a[5] >> 32 & 0xffff), (int)a[0], (int)a[1], (int)a[2], (int)a[3], text, (int)n);
    return 1;
}
SYSCALL(C3_test_text, PERM_NONE, sys_test_text);
#endif

APP(wininfo, "", "test hook: list windows and bar geometry")
{
    win_test_dump();
    printf("wininfo end\n");
    return 0;
}

/* Launches made back to back, with no time for a window in between: what two clicks cannot do on purpose */
APP(winlaunch, "<command line>...", "test hook: launch each argument as the Start menu does")
{
    for (int i = 1; i < argc; i++) printf("launched %d\n", win_launch(argv[i]));
    return 0;
}

APP(uidump, "[ms]", "test hook: list the text drawn on screen")
{
    int ms = argc > 1 ? atoi(argv[1]) : 700;
    if (!caps) caps = kmalloc_owner(sizeof(struct cap) * MAX_CAP, OWNER_KERNEL);
    if (!caps) return 1;
    ncap = 0;
    armed = true;
    win_test_redraw();
    task_sleep((uint32_t)ms);
    armed = false;
    task_sleep(20);
    for (int i = 0; i < ncap; i++)
        printf("text pid=%d x=%d y=%d w=%d h=%d of=%dx%d s=%s\n", caps[i].pid, caps[i].x, caps[i].y, caps[i].w, caps[i].h, caps[i].sw, caps[i].sh, caps[i].text);
    printf("uidump end %d\n", ncap);
    return 0;
}
void heap_test_dump(void (*line)(int owner, uint32_t size, void *p));    /* kernel/heap.c */
static void heap_line(int owner, uint32_t size, void *p)
{
    char peek[49];                                  /* the start of the block as text: often names what it is */
    const unsigned char *b = p;
    int n = size - 16 < 48 ? (int)size - 16 : 48;
    for (int i = 0; i < n; i++) peek[i] = b[i] >= 32 && b[i] < 127 ? (char)b[i] : '.';
    peek[n > 0 ? n : 0] = 0;
    printf("blk %d %u %p %s\n", owner, (unsigned)size, p, peek);
}

APP(tkill, "<number>", "test hook: call task_kill() with any argument")
{
    long long v = 0;
    const char *a = argc > 1 ? argv[1] : "0";
    bool neg = *a == '-';
    for (a += neg; *a >= '0' && *a <= '9'; a++) v = v * 10 + (*a - '0');
    int id = (int)(neg ? -v : v);               /* wraps like any int argument would */
    int r = task_kill(id);
    printf("task_kill(%d) = %d (%s)\n", id, r, task_kill_strerror(r));
    return 0;
}

APP(tessential, "<pid> <0|1>", "test hook: call task_set_essential()")
{
    if (argc != 3) return 2;
    int r = task_set_essential(atoi(argv[1]), atoi(argv[2]) != 0);
    printf("task_set_essential(%s, %s) = %d\n", argv[1], argv[2], r);
    return 0;
}

static void test_answered(uint32_t id, int action, void *ctx)
{
    (void)ctx;
    kprintf("[notifytest] id=%u action=%d\n", (unsigned)id, action);
}

APP(notifytest, "post [-s] [-a] [-p] [-app <name>] [-k <0-3>] [-b <label>] [-o <args>] <title> [body] | close <id>",
    "test hook: notifications with actions (-s sticky, -a alarm, -p as an installed app)")
{
    if (argc == 3 && !strcmp(argv[1], "close")) {
        printf("notifytest: closed=%d\n", notify_close((uint32_t)atoi(argv[2])));
        return 0;
    }
    struct notify_req r = { .app = "clock", .system = true, .body = "", .on_action = test_answered };
    int a = 2, actions = 0;
    if (argc < 3 || strcmp(argv[1], "post")) return 2;
    for (; a < argc && argv[a][0] == '-'; a++) {
        const char *opt = argv[a];
        if (!strcmp(opt, "-s")) r.flags |= NOTIFY_F_STICKY;
        else if (!strcmp(opt, "-a")) r.flags |= NOTIFY_F_ALARM;
        else if (!strcmp(opt, "-p")) r.system = false;
        else if (a + 1 >= argc) return 2;
        else if (!strcmp(opt, "-app")) r.app = argv[++a];
        else if (!strcmp(opt, "-k")) r.kind = (uint8_t)atoi(argv[++a]);
        else if (!strcmp(opt, "-o")) r.open_args = argv[++a];
        else if (!strcmp(opt, "-b") && actions < 2) r.action[actions++] = argv[++a];
        else return 2;
    }
    if (a >= argc) return 2;
    r.title = argv[a];
    if (a + 1 < argc) r.body = argv[a + 1];
    uint32_t id = 0;
    int res = notify_post_ex(&r, &id);
    printf("notifytest: res=%d id=%u\n", res, (unsigned)id);
    return 0;
}

APP(privsign, "begin|end camera|microphone|screen <name> [uid]", "test hook: start or stop using a privacy kind")
{
    static const char *const names[PRIV_KINDS] = { "camera", "microphone", "screen" };
    if (argc < 4) return 2;
    int kind = 0;
    while (kind < PRIV_KINDS && strcmp(argv[2], names[kind])) kind++;
    bool begin = !strcmp(argv[1], "begin");
    if (kind == PRIV_KINDS || (!begin && strcmp(argv[1], "end"))) return 2;
    int uid = argc > 4 ? atoi(argv[4]) : 0;
    if (begin) privacy_begin(kind, argv[3], uid);
    else privacy_end(kind, argv[3], uid);
    return 0;
}

static struct rmutex hold_lock;
static bool hold_ready;

APP(lockhold, "<ms>", "test hook: hold a kernel lock for a while")
{
    if (!hold_ready) { rmutex_init(&hold_lock); hold_ready = true; }
    uint32_t t0 = ticks;
    rmutex_lock(&hold_lock);
    printf("locked after %u ms\n", (unsigned)(ticks - t0));
    task_sleep(argc > 1 ? (uint32_t)atoi(argv[1]) : 0);
    rmutex_unlock(&hold_lock);
    printf("released\n");
    return 0;
}

APP(guihang, "", "test hook: a window whose app stops reading events")
{
    int id = win_create("Hung", 260, 120);
    if (id < 0) return 1;
    struct gfx_surface s;
    win_surface(id, &s);
    gfx_clear(&s, GFX_RGB(255, 255, 255));
    gfx_text(&s, GFX_BODY, 16, 16, "This app does not answer", GFX_RGB(28, 28, 30));
    win_present(id);
    for (;;) task_sleep(1000);
}

APP(tnote, "<name> <reason>", "test hook: call crash_note()")
{
    if (argc != 3) return 2;
    crash_note(argv[1], argv[2]);
    return 0;
}

extern uint32_t win_test_guest_delay_ms;        /* compositor.c */

APP(guestgap, "<ms>", "test hook: delay the marking of a guest window")
{
    if (argc != 2) return 2;
    win_test_guest_delay_ms = (uint32_t)atoi(argv[1]);
    return 0;
}

APP(trestart, "", "test hook: call update_restart()")
{
    printf("update_restart() = %d\n", update_restart());
    return 1;
}

APP(heapdump, "", "test hook: list the used heap blocks")
{
    heap_test_dump(heap_line);
    printf("heapdump end\n");
    return 0;
}
#endif
