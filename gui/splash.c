/* The boot, shutdown and panic screens (include/splash.h, docs/ui/boot-screen.md). No text in normal operation:
 * the logo on a plain background, at boot with a progress bar under it.
 *
 * Machine independent: all it needs is a struct display (include/display.h). Where the CPU can draw on the
 * visible buffer (mode.front) it draws there; otherwise into a buffer of screen size that is present()ed and
 * given back when the display server takes over. The panic screen needs mode.front: present() may need the
 * scheduler.
 *
 * Locking: 'lock' guards the screen and everything in 'sp'. It is also what the display server holds around
 * its own access, so a shutdown on another core cannot be painted over. splash_panic() takes no lock: it
 * runs alone, with interrupts off.
 *
 * The look is one for both themes and fixed here, not taken from ui/theme: it is up before the settings are. */
#include "kernel.h"
#include "ksync.h"
#include "gfx.h"
#include "splash.h"
#include "splash_logo.h"
#include "screen_size.h"
#include "page.h"

#define COL_BG          0xFF20242Cu
#define COL_LOGO        0xC98FB0u
#define COL_LOGO_PANIC  0x4C566Au
#define COL_TRACK       0xFF343B48u
#define COL_FILL        0xFFC98FB0u
#define COL_TITLE       0xFFC0C5CEu
#define COL_TEXT        0xFFA7ADBAu
#define COL_ASK         0xFFEBCB8Bu             /* the headline of a question */

/* Sizes in pixels, the same on every screen size. Vertical positions are relative to the middle. */
#define BAR_W           160
#define BAR_H           4
#define BAR_R           2
#define BELOW_LOGO      (SPLASH_LOGO_SIZE / 2 + 24)     /* top of the bar and of the panic title */
#define TITLE_LINE_H    20
#define DETAIL_LINE_H   18

/* A boot that has not reached the login screen after this long shows the kernel log instead */
#ifndef SPLASH_STALL_MS
#define SPLASH_STALL_MS 20000
#endif
#define STALL_POLL_MS   250
#define LOG_REDRAW_MS   1000
#define LOG_BYTES       4096
#define LOG_MARGIN      16
#define LOG_GAP         12                      /* between the headline and the log */

enum phase {
    BOOTING,                    /* ours: logo and bar */
    FAILED_BOOT,                /* ours: the kernel log */
    HANDED_OVER,                /* the display server's */
    TAKEN,                      /* ours again, for good */
    PROMPT                      /* ours while a question is up (kernel/confirm.c); then as before */
};

static struct {
    struct rmutex lock;
    const struct display *disp;
    bool opened;                /* the screen has been looked for */
    bool early;                 /* opened before multitasking: a native driver may still take over */
    struct gfx_surface s;       /* what is drawn on: the visible buffer, or 'buf' */
    uint32_t *buf;              /* NULL when the visible buffer is drawn on directly */
    size_t buf_bytes;
    enum phase phase;
    int done;                   /* boot steps ended */
    enum phase before;          /* the phase a question interrupted */
    int percent;                /* the interface size in effect, 0: 100 (splash_set_scale) */
} sp = { .lock = RMUTEX_INIT };

/* ---- drawing ---- */

/* Give the screen-sized buffer back, if there is one */
static void buffer_drop(void)
{
    screen_free(sp.buf, sp.buf_bytes);
    sp.buf = NULL;
}

/* The boot screen is at 100 % throughout; what takes the screen later is at the interface size */
static int surface_percent(void) { return sp.phase == BOOTING || sp.phase == FAILED_BOOT ? 0 : sp.percent; }

/* Make s the surface to draw on. False: no display, or no memory for a buffer. */
static bool surface_get(void)
{
    if (!sp.disp) return false;
    int w = sp.disp->mode.width, h = sp.disp->mode.height;
    if (sp.disp->mode.front) {
        gfx_surface_init(&sp.s, sp.disp->mode.front, w, h, sp.disp->mode.pitch / 4);
        gfx_set_scale(&sp.s, surface_percent());
        return true;
    }
    if (!sp.buf) {
        sp.buf_bytes = (size_t)w * h * 4;
        sp.buf = screen_alloc(sp.buf_bytes);
    }
    if (!sp.buf) return false;
    gfx_surface_init(&sp.s, sp.buf, w, h, w);
    gfx_set_scale(&sp.s, surface_percent());
    return true;
}

/* The screen in logical pixels, which layouts are made in */
static int screen_w(void) { return sp.s.scale ? sp.s.w * 100 / sp.s.scale : sp.s.w; }
static int screen_h(void) { return sp.s.scale ? sp.s.h * 100 / sp.s.scale : sp.s.h; }

void splash_set_scale(int percent)
{
    rmutex_lock(&sp.lock);
    sp.percent = percent == 100 ? 0 : percent;
    rmutex_unlock(&sp.lock);
}

static void present(int x, int y, int w, int h)
{
    if (!sp.buf) return;                                    /* drawn straight on the screen */
    struct display_rect r = { x, y, x + w, y + h };
    sp.disp->present(sp.buf, sp.s.stride * 4, &r, 1);
}

static void present_all(void) { present(0, 0, sp.s.w, sp.s.h); }      /* real pixels */

static void draw_logo(struct gfx_surface *s, uint32_t rgb)
{
    int x0 = screen_w() / 2 - SPLASH_LOGO_SIZE / 2, y0 = screen_h() / 2 - SPLASH_LOGO_SIZE / 2;
    for (int y = 0; y < SPLASH_LOGO_SIZE; y++)
        for (int x = 0; x < SPLASH_LOGO_SIZE; x++) {
            uint32_t a = splash_logo[y * SPLASH_LOGO_SIZE + x];
            if (a) gfx_cells(s, x0 + x, y0 + y, 1, 1, a << 24 | rgb);
        }
}

static void draw_bar(struct gfx_surface *s)
{
    int x = screen_w() / 2 - BAR_W / 2, y = screen_h() / 2 + BELOW_LOGO;
    int fill = BAR_W * sp.done / SPLASH_STEPS;
    gfx_rrect(s, x, y, BAR_W, BAR_H, BAR_R, COL_TRACK);
    if (fill > 0) gfx_rrect(s, x, y, fill, BAR_H, BAR_R, COL_FILL);
}

static void draw_boot(void)
{
    gfx_fill(&sp.s, 0, 0, sp.s.w, sp.s.h, COL_BG);
    draw_logo(&sp.s, COL_LOGO);
    draw_bar(&sp.s);
    present_all();
}

/* One line, centred in a line box of height line_h whose top is y */
static void draw_line(struct gfx_surface *s, int font, int y, int line_h, const char *text, uint32_t color)
{
    gfx_text(s, font, screen_w() / 2 - gfx_text_width(font, text) / 2, y + (line_h - gfx_font_height(font)) / 2, text, color);
}

/* The end of the kernel log, as many whole lines as fit */
static void draw_log(void)
{
    static char log[LOG_BYTES + 1];
    int n = klog_read(log, LOG_BYTES);
    log[n] = 0;
    int line_h = gfx_font_height(GFX_SMALL), top = LOG_MARGIN + gfx_font_height(GFX_BOLD) + LOG_GAP;
    int rows = (sp.s.h - top - LOG_MARGIN) / line_h;
    char *start = log + n;
    for (int left = rows; start > log; start--)
        if (start[-1] == '\n' && start != log + n && --left <= 0) break;
    while (*start == '\n') start++;                          /* no gap: the log begins with empty lines */

    gfx_fill(&sp.s, 0, 0, sp.s.w, sp.s.h, COL_BG);
    gfx_text(&sp.s, GFX_BOLD, LOG_MARGIN, LOG_MARGIN, "MeoOS is taking too long to start. The last messages:", COL_TITLE);
    int y = top;
    while (*start) {
        char *end = start;
        while (*end && *end != '\n') end++;
        gfx_text_n(&sp.s, GFX_SMALL, LOG_MARGIN, y, start, (int)(end - start), COL_TEXT);
        y += line_h;
        start = *end ? end + 1 : end;
    }
    present_all();
}

/* ---- the screen ---- */

static void open_screen(const struct display *(*open)(int, int))
{
    sp.disp = open(SCREEN_WANT_W, SCREEN_WANT_H);
    if (!sp.disp) return;
    sp.opened = true;
    if (surface_get()) draw_boot();
}

void splash_start(void)
{
    rmutex_lock(&sp.lock);
    if (!sp.opened) {
        open_screen(display_open_early);
        sp.early = sp.opened;
    }
    rmutex_unlock(&sp.lock);
}

const struct display *splash_display(void)
{
    rmutex_lock(&sp.lock);
    if (!sp.opened) {
        open_screen(display_open);
        sp.opened = true;                                   /* also when there is none: the backends are tried once */
    } else if (sp.early) {
        sp.early = false;
        const struct display *n = display_open_native(sp.disp);
        if (n != sp.disp) {
            sp.disp = n;
            buffer_drop();                                  /* the early display's: n may draw directly */
            if (surface_get() && sp.phase == BOOTING) draw_boot();
        }
    }
    const struct display *d = sp.disp;
    rmutex_unlock(&sp.lock);
    return d;
}

static void watch_task(void *arg)
{
    for (uint32_t waited = 0; sp.phase == BOOTING && waited < SPLASH_STALL_MS; waited += STALL_POLL_MS)
        task_sleep(STALL_POLL_MS);
    for (;;) {
        rmutex_lock(&sp.lock);
        if (sp.phase == BOOTING) {
            sp.phase = FAILED_BOOT;
            kprintf("[splash] no login screen after %u ms: showing the kernel log\n", (unsigned)SPLASH_STALL_MS);
        }
        bool on = sp.phase == FAILED_BOOT;
        if (on && surface_get()) draw_log();
        rmutex_unlock(&sp.lock);
        if (!on) return;
        task_sleep(LOG_REDRAW_MS);
    }
}

void splash_start_task(void)
{
    /* The early display stays for now: a native driver may be a module, which is not loaded yet. The display server
     * asks for it (splash_display()). */
    if (sp.early ? sp.disp != NULL : splash_display() != NULL)
        task_create("bootwatch", watch_task, NULL, 4096, PRIO_MAX, NULL);
}

void splash_step(enum splash_step done)
{
    rmutex_lock(&sp.lock);
    if ((int)done > sp.done) {
        sp.done = done;
        if (sp.phase == BOOTING && surface_get()) {
            draw_bar(&sp.s);
            present(sp.s.w / 2 - BAR_W / 2, sp.s.h / 2 + BELOW_LOGO, BAR_W, BAR_H);
        }
    }
    rmutex_unlock(&sp.lock);
}

void splash_finish(void)
{
    splash_step(SPLASH_SESSION);
    rmutex_lock(&sp.lock);
    if (sp.phase != TAKEN && sp.phase != PROMPT) {
        sp.phase = HANDED_OVER;
        buffer_drop();                                      /* present() has copied it */
    }
    rmutex_unlock(&sp.lock);
}

bool splash_screen_lock(void)
{
    rmutex_lock(&sp.lock);
    if (sp.phase != TAKEN && sp.phase != PROMPT) return true;
    rmutex_unlock(&sp.lock);
    return false;
}

void splash_screen_unlock(void) { rmutex_unlock(&sp.lock); }

bool splash_prompt_show(const char *title, const char *const *lines, int nlines, uint32_t seconds_left, bool ready)
{
    rmutex_lock(&sp.lock);
    bool ok = sp.phase != TAKEN && sp.disp;
    if (ok) {
        if (sp.phase != PROMPT) sp.before = sp.phase;
        sp.phase = PROMPT;
        if (platform_screen_take) platform_screen_take();
        ok = surface_get();
        if (!ok) sp.phase = sp.before;
    }
    if (ok) {
        char last[96];
        ksnprintf(last, sizeof(last), !ready ? "Let go of the keyboard. Cancels in %u s."
                                      : !strncmp(title, "Erase", 5) ? "Press Y to erase. Any other key cancels. %u s left."
                                      : "Press Y to continue, any other key to cancel. Cancels in %u s.", (unsigned)seconds_left);
        if (sp.disp->cursor_hide) sp.disp->cursor_hide();
        gfx_clear(&sp.s, COL_BG);
        int head = gfx_font_height(GFX_LARGE) + 8, y = (screen_h() - (nlines + 3) * TITLE_LINE_H - head) / 2;
        gfx_fill(&sp.s, 0, y - 16, screen_w() + 1, head + 32, COL_ASK);       /* a band across the screen */
        draw_line(&sp.s, GFX_LARGE, y, head, title, COL_BG);
        y += head + 2 * TITLE_LINE_H;
        for (int i = 0; i < nlines; i++, y += TITLE_LINE_H) draw_line(&sp.s, GFX_BODY, y, TITLE_LINE_H, lines[i], COL_TEXT);
        draw_line(&sp.s, GFX_BODY, y + TITLE_LINE_H, TITLE_LINE_H, last, COL_TITLE);
        present_all();
    }
    rmutex_unlock(&sp.lock);
    return ok;
}

void splash_prompt_end(void)
{
    rmutex_lock(&sp.lock);
    if (sp.phase == PROMPT) {
        sp.phase = sp.before;
        if (sp.phase == HANDED_OVER) {
            buffer_drop();                                  /* the display server draws from its own */
        } else if (sp.phase == BOOTING && surface_get()) {
            draw_boot();
        }
    }
    rmutex_unlock(&sp.lock);
}

void splash_shutdown(void)
{
    rmutex_lock(&sp.lock);
    sp.phase = TAKEN;
    if (surface_get()) {
        if (sp.disp->cursor_hide) sp.disp->cursor_hide();
        gfx_clear(&sp.s, COL_BG);
        draw_logo(&sp.s, COL_LOGO);
        present_all();
    }
    rmutex_unlock(&sp.lock);
}

bool splash_panic(const char *reason, const char *task, bool restarts)
{
    static bool entered;
    if (entered || !sp.disp) return false;                  /* a fault while drawing must not loop */
    entered = true;
    if (!sp.disp->mode.front) display_restore_firmware(false);  /* page flips: back to one visible buffer */
    if (!sp.disp->mode.front) return false;
    sp.phase = TAKEN;
    sp.buf = NULL;
    surface_get();
    struct gfx_surface *s = &sp.s;
    gfx_clear(s, COL_BG);
    draw_logo(s, COL_LOGO_PANIC);

    int y = screen_h() / 2 + BELOW_LOGO;
    draw_line(s, GFX_BOLD, y, TITLE_LINE_H, "MeoOS stopped", COL_TITLE);
    if (restarts) draw_line(s, GFX_BODY, y + TITLE_LINE_H, TITLE_LINE_H, "It will restart by itself.", COL_TEXT);
    y += 52;
    char line[128];
    ksnprintf(line, sizeof(line), "%s, task %s", reason, task);
    draw_line(s, GFX_SMALL, y, DETAIL_LINE_H, line, COL_TEXT);
    draw_line(s, GFX_SMALL, y + DETAIL_LINE_H, DETAIL_LINE_H, "MeoOS " C3OS_VERSION, COL_TEXT);
    return true;
}
