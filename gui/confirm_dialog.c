/* The desktop's drawing of a question only the keyboard may answer (include/confirm.h): a dialog of the system
 * over the dimmed screen, the size and look of the administrator dialog. It only draws: the keys are read by
 * kernel/confirm.c straight from the keyboard drivers, so nothing an app or an injected event does reaches the
 * answer, and the dialog has no buttons to press. Where there is no unlocked desktop the splash asks instead. */
#include "c3os.h"
#include "kernel.h"
#include "confirm.h"
#include "gui_session.h"
#include "win.h"
#include "settings.h"
#include "uitheme.h"
#include <string.h>

#define W           440
#define PAD         (UI_DS_BORDER + 8)
#define GAP         8
#define LINES       22          /* kernel/disks.c asks with the most */
#define LOCK_MS     500

/* Written and read under the display server's lock */
static struct {
    bool up, ready, drawn, erase;       /* erase: the last line is the warning, in the error colour */
    char title[64], line[LINES][64], last[96];
    int n;
} d;

bool confirm_dialog_up(void) { return d.up; }

bool gui_confirm_show(const char *title, const char *const *lines, int nlines, uint32_t seconds_left, bool ready)
{
    if (!win_available() || !gui_lock_within(LOCK_MS)) return false;
    bool ok = !session_shield();                /* a locked screen shows nothing but the lock */
    if (ok) {
        if (!d.up) {
            d.up = true;
            d.drawn = false;
            gui_modal_opened();
        }
        d.ready = ready;
        strlcpy(d.title, title, sizeof(d.title));
        d.n = nlines < LINES ? nlines : LINES;
        for (int i = 0; i < d.n; i++) strlcpy(d.line[i], lines[i], sizeof(d.line[i]));
        d.erase = !strncmp(title, "Erase", 5);
        ksnprintf(d.last, sizeof(d.last), !ready ? "Let go of the keyboard. %u s left."
                                          : d.erase ? "Press Y to erase. Any other key cancels. %u s left."
                                                    : "Y: continue. Any other key: cancel. %u s left.", (unsigned)seconds_left);
        gui_redraw();
    } else {
        d.up = false;
    }
    gui_unlock();
    return ok;
}

bool gui_confirm_drawn(void) { return d.up && d.drawn; }

void gui_confirm_close(void)
{
    if (!d.up || !gui_lock_within(LOCK_MS)) { d.up = false; return; }
    d.up = false;
    gui_modal_closed();
    gui_redraw();
    gui_unlock();
}

#define DS(n) (dk ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

/* With the lock held, over the dim */
void confirm_dialog_draw(struct gfx_surface *s)
{
    if (!d.up) return;
    bool dk = setting_get_int("ui.dark", 0) != 0;
    int sw, sh;
    win_screen_size(&sw, &sh);
    int h = UI_TITLE_H + 2 * PAD + (d.n + 1) * UI_DS_LINE_H + GAP;
    int x = (sw - W) / 2, y = (sh - h) / 2;
    gfx_rrect(s, x, y, W, h, UI_DS_WIN_RADIUS, DS(SURFACE));
    gfx_rrect(s, x, y + UI_TITLE_H, W, h - UI_TITLE_H, UI_DS_WIN_RADIUS, DS(BG));
    gfx_fill(s, x, y + UI_TITLE_H, W, UI_DS_WIN_RADIUS, DS(BG));                 /* square where it meets the bar */
    gfx_text(s, UI_FONT_BAR, x + (W - gfx_text_width(UI_FONT_BAR, d.title)) / 2,
             y + (UI_TITLE_H - gfx_font_height(UI_FONT_BAR)) / 2, d.title, DS(TEXT));
    gfx_rrect_border(s, x, y, W, h, UI_DS_WIN_RADIUS, UI_DS_BORDER, gui_accent_line());
    int ty = y + UI_TITLE_H + PAD;
    for (int i = 0; i < d.n; i++, ty += UI_DS_LINE_H) gfx_text(s, GFX_BODY, x + PAD, ty, d.line[i], d.erase && i == d.n - 1 ? DS(DANGER) : DS(TEXT));
    gfx_text(s, GFX_BOLD, x + PAD, ty + GAP, d.last, d.ready ? DS(TEXT_PINK) : DS(TEXT));
    d.drawn = true;
}
