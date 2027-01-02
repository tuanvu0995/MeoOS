/* What plays: the table behind the system calls, and how the sound popup and the lock screen show it
 * (gui/media_gui.h, docs/ui/media-controls.md). The rules of the table are in gui/media_core.c.
 *
 * Nothing here blocks the display server: a command is put into a queue of fixed length and the app's semaphore
 * is posted. An app that is slow or gone loses commands and holds nothing up. */
#include "kernel.h"
#include "ksync.h"
#include "media.h"
#include "session.h"
#include "string.h"
#include "uitheme.h"
#include "icons.h"
#include "hal.h"
#include "media_gui.h"
#include "media_core.h"

#define DS(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

static struct rmutex lock = RMUTEX_INIT;
static struct media_table table;
static sem_t wake[MEDIA_ENTRIES];       /* posted once for each queued command; never initialized again */
static uint32_t card_held;              /* the card's button under a press; only the display server task touches it */

static uint64_t now_ms(void) { return platform_time_us() / 1000; }

/* The signed-in user whose entries count: -1 while nobody is signed in */
static int signed_in(void)
{
    return session_state() == SESSION_NONE ? -1 : session_uid();
}

/* An entry belongs to a process, not to the thread that calls: it is named by the first task of the process, as
 * the process's windows are, so that any thread may publish and wait and the entry stays until the process ends. */
static const struct task *caller(void)
{
    return current_task->app ? &tasks[current_task->app] : current_task;
}

int media_publish_current(struct media_info *info)
{
    const struct task *me = caller();
    rmutex_lock(&lock);
    int r = media_core_publish(&table, me->id, me->serial, (int)me->uid, info, now_ms(), task_alive);
    rmutex_unlock(&lock);
    gui_wake();                  /* what plays, or its buttons, may have changed */
    return r < 0 ? r : MEDIA_OK;
}

int media_wait_current(uint32_t *button, uint32_t timeout_ms)
{
    int id = caller()->id;
    uint32_t serial = caller()->serial;
    *button = 0;
    for (bool waited = false;; waited = true) {
        rmutex_lock(&lock);
        int got = media_core_take(&table, id, serial), slot = -1;
        for (int i = 0; got == 0 && i < MEDIA_ENTRIES; i++)
            if (table.entry[i].used && table.entry[i].pid == id && table.entry[i].serial == serial) slot = i;
        /* what is left of commands that were taken without waiting would end the wait at once */
        if (slot >= 0 && !waited)
            while (sem_take(&wake[slot], 0)) {}
        rmutex_unlock(&lock);
        if (got > 0) { *button = (uint32_t)got; return 1; }
        if (got < 0) return -1;
        if (waited || !timeout_ms || slot < 0) return 0;
        sem_take(&wake[slot], timeout_ms);
    }
}

bool media_tick(void)
{
    static uint32_t seen;
    if (session_state() != SESSION_LOCKED) card_held = 0;       /* a press does not outlive its lock screen */
    rmutex_lock(&lock);
    media_core_reap(&table, signed_in(), task_alive);
    bool changed = table.version != seen;
    seen = table.version;
    rmutex_unlock(&lock);
    return changed;
}

/* A copy of the shown entry, so that drawing holds no lock. Only the display server task draws. */
static bool snapshot(struct media_info *out)
{
    int uid = signed_in();
    rmutex_lock(&lock);
    int i = uid < 0 ? -1 : media_core_current(&table, uid, task_alive);
    if (i >= 0 && out) *out = table.entry[i].info;
    rmutex_unlock(&lock);
    return i >= 0;
}

bool media_shown(void) { return snapshot(NULL); }

bool media_owner(int *pid, uint32_t *serial)
{
    int uid = signed_in();
    rmutex_lock(&lock);
    int i = uid < 0 ? -1 : media_core_current(&table, uid, task_alive);
    if (i >= 0) { *pid = table.entry[i].pid; *serial = table.entry[i].serial; }
    rmutex_unlock(&lock);
    return i >= 0;
}

bool media_send(uint32_t button)
{
    int pid = 0;
    uint32_t serial = 0;
    int uid = signed_in();
    rmutex_lock(&lock);
    int i = uid < 0 ? -1 : media_core_current(&table, uid, task_alive);
    bool sent = i >= 0 && media_core_command(&table, i, button);
    if (sent) {
        pid = table.entry[i].pid;
        serial = table.entry[i].serial;
        sem_post(&wake[i]);
    }
    rmutex_unlock(&lock);
    gui_wake();                  /* what plays, or its buttons, may have changed */
    if (sent) gui_media_wake(pid, serial);      /* after the lock: it takes the display server's */
    return sent;
}

/* ---- drawing ---- */

#define BUTTONS 3
static const uint32_t button_of[BUTTONS] = { MEDIA_PREVIOUS, MEDIA_PLAY_PAUSE, MEDIA_NEXT };

/* The i-th button of a block of three that ends at `right`, centred in a block `h` high at y */
static void button_rect(int i, int right, int y, int h, int *bx, int *by)
{
    *bx = right - (BUTTONS - i) * UI_DS_ICON_BTN_W - (BUTTONS - 1 - i) * UI_DS_CTRL_GAP;
    *by = y + (h - UI_DS_CTRL_H) / 2;
}

static uint32_t button_at(int right, int y, int h, int px, int py)
{
    for (int i = 0; i < BUTTONS; i++) {
        int bx, by;
        button_rect(i, right, y, h, &bx, &by);
        if (px >= bx && px < bx + UI_DS_ICON_BTN_W && py >= by && py < by + UI_DS_CTRL_H) return button_of[i];
    }
    return 0;
}

/* `text` in at most `w` pixels: cut between characters and ended with an ellipsis */
static void fitted(struct gfx_surface *s, int font, int x, int y, int w, const char *text, uint32_t color)
{
    if (gfx_text_width(font, text) <= w) { gfx_text(s, font, x, y, text, color); return; }
    char cut[MEDIA_TITLE_MAX + 4];
    int n = (int)strlen(text);                       /* sanitized: ended within its field */
    while (n > 0) {
        do n--; while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80);
        memcpy(cut, text, (size_t)n);
        memcpy(cut + n, "\xE2\x80\xA6", 4);
        if (gfx_text_width(font, cut) <= w) break;
    }
    gfx_text(s, font, x, y, cut, color);
}

/* Is pixel (i, j) of a cover outside its rounded corners? Pixel centres against the corner's circle. */
static bool outside_corner(int i, int j)
{
    int dx = i < UI_DS_RADIUS ? i : MEDIA_COVER - 1 - i, dy = j < UI_DS_RADIUS ? j : MEDIA_COVER - 1 - j;
    if (dx >= UI_DS_RADIUS || dy >= UI_DS_RADIUS) return false;
    int cx = 2 * (UI_DS_RADIUS - dx) - 1, cy = 2 * (UI_DS_RADIUS - dy) - 1;
    return cx * cx + cy * cy > 4 * UI_DS_RADIUS * UI_DS_RADIUS;
}

/* The cover (or a plain tile), the two texts and the three buttons, in (x, y, w, h) */
static void draw_entry(struct gfx_surface *s, const struct media_info *m, int x, int y, int w, int title_mid,
                       int artist_mid, bool dark, uint32_t hot)
{
    int cy = y, h = MEDIA_ROW_H;
    if (m->has_cover) {
        for (int j = 0; j < MEDIA_COVER; j++)
            for (int i = 0; i < MEDIA_COVER; i++)
                if (!outside_corner(i, j))
                    gfx_cells(s, x + i, cy + j, 1, 1, 0xFF000000u | m->cover[j * MEDIA_COVER + i]);
    } else {
        gfx_rrect(s, x, cy, MEDIA_COVER, MEDIA_COVER, UI_DS_RADIUS, UI_DS_TEAL);
        icon12(s, "note", x + (MEDIA_COVER - ICON12) / 2, cy + (MEDIA_COVER - ICON12) / 2, DS(ON_ACCENT));
    }
    int tx = x + MEDIA_COVER + UI_DS_SP4;
    int bx0, by0;
    button_rect(0, x + w, y, h, &bx0, &by0);
    int tw = bx0 - UI_DS_SP4 - tx;
    /* title_mid, artist_mid: the middles of the two lines, from the top of the row */
    fitted(s, GFX_BODY, tx, y + title_mid - gfx_font_height(GFX_BODY) / 2, tw, m->title, DS(TEXT));
    fitted(s, GFX_SMALL, tx, y + artist_mid - gfx_font_height(GFX_SMALL) / 2, tw, m->artist, DS(DIM));
    const char *icons[BUTTONS] = { "prev", m->state == MEDIA_PLAYING ? "pause" : "play", "next" };
    for (int i = 0; i < BUTTONS; i++) {
        int bx, by;
        button_rect(i, x + w, y, h, &bx, &by);
        bool on = (m->buttons & button_of[i]) != 0;
        gfx_rrect(s, bx, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H, UI_DS_RADIUS, on && hot == button_of[i] ? DS(HOVER) : DS(SURFACE));
        gfx_rrect_border(s, bx, by, UI_DS_ICON_BTN_W, UI_DS_CTRL_H, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
        icon10(s, icons[i], bx + (UI_DS_ICON_BTN_W - ICON10) / 2, by + (UI_DS_CTRL_H - ICON10) / 2, on ? DS(TEXT) : DS(DIM));
    }
}

void media_draw_row(struct gfx_surface *s, int x, int y, int w, bool dark, uint32_t hot)
{
    static struct media_info shown;
    /* a title line of 18 px and an artist line of 16 px, centred together in the popup's 44 px song row */
    if (snapshot(&shown)) draw_entry(s, &shown, x, y, w, 8, 25, dark, hot);
}

uint32_t media_row_button(int x, int y, int w, int px, int py)
{
    return button_at(x + w, y, MEDIA_ROW_H, px, py);
}

/* The card: a panel with the row in it, 8 px in from its sides */
#define CARD_PAD_X (UI_DS_BORDER + 8)
#define CARD_PAD_Y ((MEDIA_CARD_H - MEDIA_ROW_H) / 2)

void media_draw_card(struct gfx_surface *s, int x, int y, int w, bool dark)
{
    static struct media_info shown;
    if (!snapshot(&shown)) return;
    gfx_rrect(s, x, y, w, MEDIA_CARD_H, UI_DS_RADIUS, DS(BG));               /* the lock box's own colour */
    gfx_rrect_border(s, x, y, w, MEDIA_CARD_H, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
    draw_entry(s, &shown, x + CARD_PAD_X, y + CARD_PAD_Y, w - 2 * CARD_PAD_X, 7, 26, dark, 0);
}

static uint32_t card_button(int x, int y, int w, int px, int py)
{
    if (!media_shown()) return 0;
    return button_at(x + w - CARD_PAD_X, y + CARD_PAD_Y, MEDIA_ROW_H, px, py);
}

void media_card_press(int x, int y, int w, int px, int py)
{
    card_held = card_button(x, y, w, px, py);
}

void media_card_release(int x, int y, int w, int px, int py)
{
    uint32_t held = card_held;
    card_held = 0;
    if (held && card_button(x, y, w, px, py) == held) media_send(held);
}
