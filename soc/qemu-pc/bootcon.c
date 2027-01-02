/* The screen of a PC booted by UEFI (docs/platforms/pc-boot.md): the kernel log as text on the firmware framebuffer,
 * from the moment the page tables are up, and that framebuffer as the display of the desktop.
 *
 * A normal boot shows none of it: the console keeps its lines and draws them only when the kernel faults, or
 * when the desktop is to wait for a key so that the log can be read: after a crash of the run before, after
 * Esc was pressed during the boot, or always in a BOOTCON_HOLD=1 build (without a working keyboard it then
 * stays for good). Without a firmware framebuffer (Multiboot) every function here does nothing. */
#include "kernel.h"
#include "bootinfo.h"
#include "bootlog.h"
#include "display.h"
#include "gfx.h"
#include "splash.h"
#include "vinput.h"
#include "soc.h"

#define MAX_COLS 200
#define MAX_ROWS 90
#define CELL_MAX 64                     /* largest glyph cell, in pixels each way */
#define TEXT_COLOR 0xFFE0E0E0u          /* a grey reads the same as RGB and as BGR */

struct screen { uint8_t *fb; int width, height, pitch; };

static struct {
    struct screen out[1 + BOOT_MIRRORS];    /* the framebuffer of the desktop first */
    int nout;                           /* 0: no console */
    int cw, ch, scale, cols, rows, col, row;
    bool drawing;
} con;
#ifdef BOOTCON_HOLD
static bool hold = true;                /* the desktop waits for a key before its first frame */
#else
static bool hold;
#endif
static char text[MAX_ROWS][MAX_COLS];
static uint32_t cell[CELL_MAX * CELL_MAX];

static void draw_cell(int col, int row, char c)
{
    struct gfx_surface s;
    gfx_surface_init(&s, cell, con.cw, con.ch, con.cw);
    gfx_fill(&s, 0, 0, con.cw, con.ch, 0xFF000000u);
    if (c > ' ') gfx_text_n(&s, GFX_SMALL, 0, 0, &c, 1, TEXT_COLOR);
    for (int i = 0; i < con.nout; i++) {
        const struct screen *o = &con.out[i];
        uint8_t *to = o->fb + (size_t)row * con.ch * con.scale * o->pitch + (size_t)col * con.cw * con.scale * 4;
        for (int y = 0; y < con.ch * con.scale; y++, to += o->pitch) {
            uint32_t *p = (uint32_t *)to;
            for (int x = 0; x < con.cw * con.scale; x++) p[x] = cell[y / con.scale * con.cw + x / con.scale];
        }
    }
}

static void redraw(void)
{
    for (int i = 0; i < con.nout; i++)
        for (int y = 0; y < con.out[i].height; y++) memset(con.out[i].fb + (size_t)y * con.out[i].pitch, 0, (size_t)con.out[i].width * 4);
    for (int r = 0; r < con.rows; r++)
        for (int c = 0; c < con.cols; c++)
            if (text[r][c] > ' ') draw_cell(c, r, text[r][c]);
}

static void newline(void)
{
    con.col = 0;
    if (++con.row < con.rows) return;
    int by = con.rows / 3 ? con.rows / 3 : 1;          /* several lines at once: a redraw is slow */
    memmove(text[0], text[by], (size_t)(con.rows - by) * MAX_COLS);
    memset(text[con.rows - by], 0, (size_t)by * MAX_COLS);
    con.row = con.rows - by;
    if (con.drawing) redraw();
}

void bootcon_putc(char c)
{
    if (!con.nout || c == '\r') return;
    irq_state_t f = arch_irq_save();
    if (c == '\n') newline();
    else {
        if ((unsigned char)c >= 0x7f) c = '?';
        if (c == '\t') c = ' ';
        if ((unsigned char)c >= ' ') {
            if (con.col == con.cols) newline();
            text[con.row][con.col] = c;
            if (con.drawing) draw_cell(con.col, con.row, c);
            con.col++;
        }
    }
    arch_irq_restore(f);
}

void bootcon_take(void)
{
    if (!con.nout) return;
    bool had = con.drawing;
    con.drawing = true;                 /* first: no more frames of the desktop */
    display_restore_firmware(false);    /* a native driver may be showing another buffer */
    if (had) return;
    redraw();
}

/* The machine stays on although it should be off or restarting: an empty screen for the last words */
void bootcon_last_words(void)
{
    if (!con.nout) return;
    memset(text, 0, sizeof(text));
    con.row = con.col = 0;
    con.drawing = true;
    display_restore_firmware(false);
    redraw();
}

/* Add one framebuffer to the console; the first fixes the size of the characters */
static void add_screen(const struct boot_fb *b)
{
    if (b->bpp != 32 || b->pitch < b->width * 4) return;
    int scale = con.nout ? con.scale : b->height >= 1440 ? 2 : 1;
    int cols = (int)b->width / (con.cw * scale), rows = (int)b->height / (con.ch * scale);
    if (cols < 1 || rows < 1) return;
    uint8_t *fb = arch_map_io(b->addr, (size_t)b->pitch * b->height, IO_WRITE_COMBINE);
    if (!fb) return;
    con.scale = scale;
    if (cols < con.cols) con.cols = cols;
    if (rows < con.rows) con.rows = rows;
    con.out[con.nout++] = (struct screen){ fb, (int)b->width, (int)b->height, (int)b->pitch };
}

void bootcon_start(void)
{
    const struct boot_fb *first = platform_boot_fb();
    if (!first) return;
    con.cw = gfx_font_advance(GFX_SMALL);
    con.ch = gfx_font_height(GFX_SMALL);
    if (con.cw <= 0 || con.ch <= 0 || con.cw * con.ch > CELL_MAX * CELL_MAX) return;
    con.cols = MAX_COLS;
    con.rows = MAX_ROWS;
    add_screen(first);
    for (uint32_t i = 0; i < boot_info.nmirror; i++) add_screen(&boot_info.mirror[i]);
    if (!con.nout) return;
    con.drawing = hold;
    if (con.drawing) redraw();
    /* what was logged before there was a screen, the EFI stage's part included */
    uint64_t pos = 0, lost = 0;
    char part[128];
    for (size_t n; (n = bootlog_read(&pos, part, sizeof(part), &lost)) != 0; )
        for (size_t i = 0; i < n; i++) bootcon_putc(part[i]);
}

/* ---- between the desktop and the screen (drivers/video/bootfb.c) ---- */
static struct display gate[2];          /* the boot framebuffer's, then a native driver's */
static unsigned ngate;
static void (*copy_out)(const void *, int, const struct display_rect *, int);

/* While the console has the screen, the desktop's frames are not shown */
static void present(const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    if (!con.drawing) copy_out(src, src_pitch, rects, n);
}

/* The same for a driver that flips: nothing of the desktop's reaches the screen while the console has it */
static bool (*try_out)(const void *, int, const struct display_rect *, int, void (*)(void));
static void *(*begin_out)(uint32_t *, void (*)(void));

static bool try_present(const void *src, int src_pitch, const struct display_rect *rects, int n, void (*wake)(void))
{
    return con.drawing ? true : try_out(src, src_pitch, rects, n, wake);
}

/* NULL without a wake(): there is nothing to wait for */
static void *draw_begin(uint32_t *age, void (*wake)(void)) { return con.drawing ? NULL : begin_out(age, wake); }

const struct display *platform_screen_gate(const struct display *d)
{
    /* The second call replaces the first: its own struct, so that the caller sees another display */
    struct display *g = &gate[ngate ? 1 : 0];
    *g = *d;
    copy_out = d->present;
    g->present = present;
    if (d->try_present) try_out = d->try_present, g->try_present = try_present;
    if (d->draw_begin) begin_out = d->draw_begin, g->draw_begin = draw_begin;
    g->mode.front = NULL;               /* nobody draws into it behind the console's back */
    ngate++;
    return g;
}

/* A question has to be seen: the log leaves the screen for good */
void platform_screen_take(void) { con.drawing = false; }

void platform_screen_hold(void) { hold = true; }

/* Was Esc pressed while the machine booted? What was typed before there is a desktop goes nowhere else. */
static bool escape_pressed(void)
{
    struct vinput_event e;
    bool esc = false;
    while (vinput_poll(&e))
        if (e.type == 1 && e.kind == 1 && e.code == 1 && e.value == 1) esc = true;
    return esc;
}

/* Called by the display server before its first frame */
void platform_screen_wait(void)
{
    if (!con.nout) return;
    bool asked = escape_pressed();
    if (!hold && !asked) return;
    hold = false;                       /* once: a display server that starts again does not wait */
    splash_finish();                    /* the boot is over: nothing is late while the log is being read */
    bootcon_take();
    kprintf("[boot] press a key on the keyboard to show the desktop\n");
    while (con.drawing) {
        struct vinput_event e;
        while (vinput_poll(&e))
            if (e.type == 1 && e.kind == 1 && e.value == 1) {      /* a key went down */
                kprintf("[input] a key was pressed: the keyboard works\n");
                con.drawing = false;
                return;
            }
        task_sleep(20);
    }
}
