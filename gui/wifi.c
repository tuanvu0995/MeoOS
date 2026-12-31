/* The Wi-Fi control of the bar: see wifi_gui.h. Everything here runs in the display server and reads only the
 * Wi-Fi service's last view (wifi_service_view()); what the user does goes to the service as a request it carries
 * out in its next round, or to the setting wifi.on. */
#include "kernel.h"
#include "monocypher.h"
#include "netapi.h"
#include "settings.h"
#include "uitheme.h"
#include "icons.h"
#include "win.h"
#include "wifi_gui.h"
#include "wifi_service.h"
#include <string.h>

#define DS(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)
#define PAD_Y       4
#define PAD_X       (UI_DS_BORDER + 8)
#define SEP_H       9               /* a separator line and the space around it */
#define HEAD_H      28              /* "Wi-Fi" and the switch */
#define CAPTION_H   20
#define ROW_H       24
#define NEAR_MAX    8               /* networks listed under "Nearby" */
#define FIELD_Y     26              /* the password field, from the top of its row */
#define BUTTONS_Y   50              /* the buttons under it */
#define WRONG_H     18              /* the line "Wrong password." between the two */
#define ASK_H       (BUTTONS_Y + UI_DS_CTRL_H + 4 - ROW_H)   /* what the field and the buttons add under a row */
#define DIM_ALPHA   0x5Au           /* the faint part of a sign of signal */

/* the last view of the service */
static struct c3_wifi_status st;
static struct c3_wifi_network list[C3_WIFI_NETWORKS];
static unsigned count, version;

/* the password being typed: for the network `ask`, shown under its row */
static struct {
    uint8_t ssid_len, ssid[32];     /* ssid_len 0: none asked */
    char password[64];
    unsigned len;
    bool show, wrong, sent;         /* sent: Join was pressed; a refusal shows "Wrong password." */
} ask;

static void look(void)
{
    count = wifi_service_view(&st, list, C3_WIFI_NETWORKS, &version);
}

static bool same(const uint8_t *a, unsigned alen, const uint8_t *b, unsigned blen)
{
    return alen == blen && !memcmp(a, b, alen);
}

static void forget_typed(void)
{
    crypto_wipe(&ask, sizeof(ask));
}

bool wifi_gui_present(void) { return wifi_service_present(); }

/* ---- signs ---- */

static const char *level(int rssi)
{
    return rssi >= -55 ? "wifi" : rssi >= -67 ? "wifi2" : rssi >= -78 ? "wifi1" : "wifidot";
}

/* the faint full sign, and over it as much of it as the signal is strong */
static void signal(struct gfx_surface *s, int size, int x, int y, int rssi, uint32_t color)
{
    icon_draw(s, size, "wifi", x, y, DIM_ALPHA << 24 | (color & 0xFFFFFFu));
    icon_draw(s, size, level(rssi), x, y, color);
}

void wifi_cell_draw(struct gfx_surface *s, int x, int y, bool dark)
{
    uint32_t faint = DIM_ALPHA << 24 | (DS(TEXT) & 0xFFFFFFu);
    if (st.state == C3_WIFI_CONNECTED) {
        signal(s, ICON12, x, y, st.rssi, DS(TEXT));
        return;
    }
    icon12(s, "wifi", x, y, faint);
    if (st.state == C3_WIFI_JOINING) icon12(s, "wifidot", x, y, DS(BUSY_MARK));
    else if (st.state == C3_WIFI_OFF) icon12(s, "wifislash", x, y, DS(TEXT));
}

void wifi_switch(void)
{
    setting_set_int("wifi.on", st.state == C3_WIFI_OFF);
    forget_typed();
}

bool wifi_tile_state(char *state, unsigned size)
{
    if (st.state == C3_WIFI_OFF) strlcpy(state, "Off", size);
    else if (st.state != C3_WIFI_CONNECTED) strlcpy(state, "Not joined", size);
    else {
        unsigned n = st.ssid_len < size ? st.ssid_len : size - 1;
        memcpy(state, st.ssid, n);
        state[n] = 0;
    }
    return st.state != C3_WIFI_OFF;
}

/* ---- places ---- */

/* The networks under "Nearby": all but the one joined or being joined */
static unsigned nearby(const struct c3_wifi_network *out[NEAR_MAX])
{
    bool current = st.state == C3_WIFI_CONNECTED || st.state == C3_WIFI_JOINING;
    unsigned n = 0;
    for (unsigned i = 0; i < count && n < NEAR_MAX; i++)
        if (!list[i].connected && !(current && same(list[i].ssid, list[i].ssid_len, st.ssid, st.ssid_len)))
            out[n++] = &list[i];
    return n;
}

struct places {
    int head_y, current_y, caption_y, rows_y, none_y, other_y, settings_y, h;
    unsigned n;
    int asked;                      /* the row that has the password under it, or -1 */
    const struct c3_wifi_network *net[NEAR_MAX];
};

static int extra(void) { return ASK_H + (ask.wrong ? WRONG_H : 0); }

static void places(struct places *p, int y)
{
    int at = y + PAD_Y;
    p->head_y = at, at += HEAD_H + SEP_H;
    p->current_y = p->caption_y = p->rows_y = p->none_y = p->other_y = -1;
    p->asked = -1;
    p->n = 0;
    if (st.state != C3_WIFI_OFF) {
        if (st.state == C3_WIFI_CONNECTED || st.state == C3_WIFI_JOINING) p->current_y = at, at += ROW_H + SEP_H;
        p->n = nearby(p->net);
        if (p->n) {
            p->caption_y = at, at += CAPTION_H;
            p->rows_y = at;
            for (unsigned i = 0; i < p->n; i++) {
                at += ROW_H;
                if (ask.ssid_len && same(p->net[i]->ssid, p->net[i]->ssid_len, ask.ssid, ask.ssid_len))
                    p->asked = (int)i, at += extra();
            }
        } else if (p->current_y < 0) {
            p->none_y = at, at += ROW_H;
        }
        p->other_y = at, at += ROW_H + SEP_H;
    }
    p->settings_y = at, at += ROW_H;
    p->h = at + PAD_Y + UI_DS_BORDER - y;
}

int wifi_popup_height(void)
{
    struct places p;
    places(&p, 0);
    return p.h;
}

/* the top of row i of the list */
static int row_y(const struct places *p, unsigned i)
{
    return p->rows_y + (int)i * ROW_H + (p->asked >= 0 && (int)i > p->asked ? extra() : 0);
}

static int button_w(const char *label) { return gfx_text_width(GFX_SMALL, label) + 2 * (UI_DS_BTN_PAD + UI_DS_BORDER); }

/* The three buttons under the field: Show at the left, Cancel and Join at the right */
static void buttons(int x, int top, int *show_x, int *cancel_x, int *join_x)
{
    int lx = x + PAD_X + UI_DS_ICON_TILE + UI_DS_SP4;
    (void)top;
    *show_x = lx;
    *join_x = x + WIFI_POPUP_W - PAD_X - button_w("Join");
    *cancel_x = *join_x - UI_DS_SP2 - button_w("Cancel");
}

/* ---- input ---- */

int wifi_popup_at(int x, int y, int px, int py)
{
    struct places p;
    places(&p, y);
    if (px < x || px >= x + WIFI_POPUP_W || py < y || py >= y + p.h) return WIFI_HIT_NONE;
    int sx = x + WIFI_POPUP_W - PAD_X - UI_DS_SWITCH_W;
    if (py >= p.head_y && py < p.head_y + HEAD_H)
        return px >= sx - UI_DS_SP2 && px < sx + UI_DS_SWITCH_W + UI_DS_SP2 ? WIFI_HIT_SWITCH : WIFI_HIT_NONE;
    if (p.current_y >= 0 && py >= p.current_y && py < p.current_y + ROW_H)
        return st.state == C3_WIFI_JOINING && px >= x + WIFI_POPUP_W - PAD_X - ICON12 - UI_DS_SP2 ? WIFI_HIT_STOP
             : WIFI_HIT_CURRENT;
    for (unsigned i = 0; i < p.n; i++) {
        int ry = row_y(&p, i);
        if (py >= ry && py < ry + ROW_H) return WIFI_HIT_NET + (int)i;
        if ((int)i == p.asked && py >= ry + ROW_H && py < ry + ROW_H + extra()) {
            int show_x, cancel_x, join_x, by = ry + BUTTONS_Y + (ask.wrong ? WRONG_H : 0);
            buttons(x, ry, &show_x, &cancel_x, &join_x);
            if (py >= ry + FIELD_Y && py < ry + FIELD_Y + UI_DS_CTRL_H) return WIFI_HIT_FIELD;
            if (py < by || py >= by + UI_DS_CTRL_H) return WIFI_HIT_NONE;
            if (px >= show_x && px < show_x + button_w("Show")) return WIFI_HIT_SHOW;
            if (px >= cancel_x && px < cancel_x + button_w("Cancel")) return WIFI_HIT_CANCEL;
            if (px >= join_x && px < join_x + button_w("Join")) return WIFI_HIT_JOIN;
            return WIFI_HIT_NONE;
        }
    }
    if (p.other_y >= 0 && py >= p.other_y && py < p.other_y + ROW_H) return WIFI_HIT_OTHER;
    if (py >= p.settings_y && py < p.settings_y + ROW_H) return WIFI_HIT_SETTINGS;
    return WIFI_HIT_NONE;
}

void wifi_popup_open(void)
{
    forget_typed();
    look();
    if (st.state != C3_WIFI_OFF) wifi_service_ask(WIFI_ASK_SCAN, NULL, 0, "");
}

static void join_typed(void)
{
    if (ask.len < 8) { ask.wrong = true; return; }          /* WPA2 wants 8 characters at least */
    ask.sent = true;
    ask.wrong = false;
    wifi_service_ask(WIFI_ASK_JOIN, ask.ssid, ask.ssid_len, ask.password);
}

void wifi_popup_press(int hit)
{
    struct places p;
    places(&p, 0);
    if (hit == WIFI_HIT_SWITCH) {
        wifi_switch();
    } else if (hit == WIFI_HIT_STOP) {
        wifi_service_ask(WIFI_ASK_LEAVE, NULL, 0, "");
    } else if (hit == WIFI_HIT_SHOW) {
        ask.show = !ask.show;
    } else if (hit == WIFI_HIT_CANCEL) {
        forget_typed();
    } else if (hit == WIFI_HIT_JOIN) {
        join_typed();
    } else if (hit >= WIFI_HIT_NET && hit - WIFI_HIT_NET < (int)p.n) {
        const struct c3_wifi_network *n = p.net[hit - WIFI_HIT_NET];
        if (n->security == 1 && !n->known) {                /* a password first, under the row */
            if (same(n->ssid, n->ssid_len, ask.ssid, ask.ssid_len)) return;
            forget_typed();
            ask.ssid_len = n->ssid_len;
            memcpy(ask.ssid, n->ssid, n->ssid_len);
        } else if (n->security == 0 || n->security == 1) {  /* open, or its password is remembered */
            forget_typed();
            wifi_service_ask(WIFI_ASK_JOIN, n->ssid, n->ssid_len, "");
        }
    }
}

bool wifi_popup_key(uint32_t key, uint32_t ch)
{
    if (!ask.ssid_len) return false;
    if (key == WK_BACKSPACE) {
        if (ask.len) ask.password[--ask.len] = 0;
    } else if (key == WK_ENTER) {
        join_typed();
    } else if (ch >= 32 && ch < 127 && ask.len < 63) {
        ask.password[ask.len++] = (char)ch;
    } else {
        return false;
    }
    if (key != WK_ENTER) ask.wrong = false;
    return true;
}

bool wifi_gui_tick(bool open)
{
    static unsigned seen;
    static uint32_t settings;
    if (!open && (ask.ssid_len || ask.len)) forget_typed();
    look();
    if (ask.sent && same(st.ssid, st.ssid_len, ask.ssid, ask.ssid_len)) {
        if (st.state == C3_WIFI_CONNECTED) forget_typed();
        else if (st.state == C3_WIFI_IDLE && st.error == C3_WIFI_PASSWORD) ask.sent = false, ask.wrong = true;
    }
    bool changed = version != seen || settings_version() != settings;
    seen = version;
    settings = settings_version();
    return changed;
}

/* ---- drawing ---- */

static void separator(struct gfx_surface *s, int x, int above, bool dark)
{
    gfx_fill(s, x + UI_DS_BORDER, above - SEP_H + (SEP_H - UI_DS_BORDER) / 2, WIFI_POPUP_W - 2 * UI_DS_BORDER, UI_DS_BORDER, DS(LINE));
}

static void text(struct gfx_surface *s, int font, int x, int y, int h, const char *t, uint32_t color)
{
    gfx_text(s, font, x, y + (h - gfx_font_height(font)) / 2, t, color);
}

static void text_n(struct gfx_surface *s, int font, int x, int y, int h, const uint8_t *t, unsigned len, uint32_t color)
{
    char name[33];
    memcpy(name, t, len);
    name[len] = 0;
    text(s, font, x, y, h, name, color);
}

/* A row: a 16 px tile with a 10 px sign (or a bare 12 px icon), the label, and `end` kept free at the right */
static int draw_row(struct gfx_surface *s, int x, int y, const char *icon, int rssi, uint32_t tile, int end,
                    bool hot, bool dark)
{
    if (hot) gfx_fill(s, x + UI_DS_BORDER, y, WIFI_POPUP_W - 2 * UI_DS_BORDER, ROW_H, DS(HOVER));
    int tx = x + PAD_X, ty = y + (ROW_H - UI_DS_ICON_TILE) / 2;
    if (tile) {
        uint32_t fg = tile == UI_DS_PINK ? DS(ON_ACCENT) : DS(TEXT);
        int ix = tx + (UI_DS_ICON_TILE - ICON10) / 2, iy = ty + (UI_DS_ICON_TILE - ICON10) / 2;
        gfx_fill(s, tx, ty, UI_DS_ICON_TILE, UI_DS_ICON_TILE, tile);
        if (icon) icon10(s, icon, ix, iy, fg);
        else signal(s, ICON10, ix, iy, rssi, fg);
    } else if (icon) {
        icon12(s, icon, tx + (UI_DS_ICON_TILE - ICON12) / 2, ty + (UI_DS_ICON_TILE - ICON12) / 2, DS(TEXT));
    }
    int lx = tx + UI_DS_ICON_TILE + UI_DS_SP4;
    gfx_clip(s, lx, y, x + WIFI_POPUP_W - PAD_X - end - lx, ROW_H);
    return lx;
}

static void draw_switch(struct gfx_surface *s, int x, int y, bool on, bool dark)
{
    int w = UI_DS_SWITCH_W, h = UI_DS_SWITCH_H, k = UI_DS_SWITCH_KNOB;
    gfx_rrect(s, x, y, w, h, h / 2, DS(LINE));
    gfx_rrect(s, x + UI_DS_BORDER, y + UI_DS_BORDER, w - 2 * UI_DS_BORDER, h - 2 * UI_DS_BORDER, h / 2 - UI_DS_BORDER,
              on ? UI_DS_GREEN : DS(BAR_BG));
    int kx = on ? x + w - UI_DS_BORDER - k : x + UI_DS_BORDER;
    gfx_rrect(s, kx, y + UI_DS_BORDER, k, k, k / 2, on ? DS(ON_ACCENT) : DS(DIM));
}

static void draw_button(struct gfx_surface *s, int x, int y, const char *label, bool primary, bool dark)
{
    int w = button_w(label);
    if (primary) {
        gfx_rrect(s, x, y, w, UI_DS_CTRL_H, UI_DS_RADIUS, UI_DS_PINK);
    } else {
        gfx_rrect(s, x, y, w, UI_DS_CTRL_H, UI_DS_RADIUS, DS(SURFACE));
        gfx_rrect_border(s, x, y, w, UI_DS_CTRL_H, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
    }
    text(s, GFX_SMALL, x + (w - gfx_text_width(GFX_SMALL, label)) / 2, y, UI_DS_CTRL_H, label,
         primary ? DS(ON_ACCENT) : DS(TEXT));
}

/* The field and the buttons under row y */
static void draw_ask(struct gfx_surface *s, int x, int y, int lx, bool dark)
{
    gfx_fill(s, x + UI_DS_BORDER, y, WIFI_POPUP_W - 2 * UI_DS_BORDER, ROW_H + extra(), DS(SURFACE));
    int fx = lx, fy = y + FIELD_Y, fw = x + WIFI_POPUP_W - PAD_X - fx, fh = UI_DS_CTRL_H;
    gfx_rrect(s, fx, fy, fw, fh, UI_DS_RADIUS, DS(BG));
    if (ask.wrong) {
        gfx_rrect_border(s, fx, fy, fw, fh, UI_DS_RADIUS, UI_DS_BORDER, UI_DS_RED);
    } else {                        /* the focus ring: 2 px outside the field */
        gfx_rrect_border(s, fx - UI_DS_BORDER, fy - UI_DS_BORDER, fw + 2 * UI_DS_BORDER, fh + 2 * UI_DS_BORDER,
                         UI_DS_RADIUS + UI_DS_BORDER, 2, DS(TEXT_PINK));
    }
    char shown[64 * 3 + 1];
    unsigned n = 0;
    for (unsigned i = 0; i < ask.len; i++) {
        if (ask.show) shown[n++] = ask.password[i];
        else memcpy(shown + n, "\xE2\x80\xA2", 3), n += 3;  /* U+2022 bullet */
    }
    shown[n] = 0;
    int tx = fx + UI_DS_SP2 + UI_DS_BORDER;
    gfx_clip(s, fx, fy, fw, fh);
    text(s, GFX_SMALL, tx, fy, fh, shown, DS(TEXT));
    int cx = tx + gfx_text_width(GFX_SMALL, shown);
    gfx_fill(s, cx, fy + (fh - gfx_font_height(GFX_SMALL)) / 2, UI_DS_CARET_W, gfx_font_height(GFX_SMALL), DS(TEXT));
    gfx_clip_reset(s);
    crypto_wipe(shown, sizeof(shown));
    int by = y + BUTTONS_Y;
    if (ask.wrong) {
        text(s, GFX_SMALL, lx, by, WRONG_H, "Wrong password.", DS(TEXT_RED));
        by += WRONG_H;
    }
    int show_x, cancel_x, join_x;
    buttons(x, y, &show_x, &cancel_x, &join_x);
    draw_button(s, show_x, by, ask.show ? "Hide" : "Show", false, dark);
    draw_button(s, cancel_x, by, "Cancel", false, dark);
    draw_button(s, join_x, by, "Join", true, dark);
}

void wifi_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot)
{
    struct places p;
    places(&p, y);
    int right = x + WIFI_POPUP_W - PAD_X;
    text(s, GFX_BOLD, x + PAD_X, p.head_y, HEAD_H, "Wi-Fi", DS(TEXT));
    draw_switch(s, right - UI_DS_SWITCH_W, p.head_y + (HEAD_H - UI_DS_SWITCH_H) / 2, st.state != C3_WIFI_OFF, dark);
    separator(s, x, p.head_y + HEAD_H + SEP_H, dark);
    if (p.current_y >= 0) {
        bool joined = st.state == C3_WIFI_CONNECTED;
        separator(s, x, p.current_y + ROW_H + SEP_H, dark);
        /* the cross that stops a join is the small one, a little in from the edge (as the design has it) */
        int stop_x = right - ICON10 - UI_DS_SP2;
        int busy_x = stop_x - UI_DS_SP5 - gfx_text_width(GFX_SMALL, "Connecting...");
        int end = joined ? ICON12 + UI_DS_SP4 : right - busy_x + UI_DS_SP4;
        int lx = draw_row(s, x, p.current_y, NULL, joined ? st.rssi : -100, joined ? UI_DS_PINK : DS(LINE), end,
                          false, dark);
        text_n(s, GFX_BODY, lx, p.current_y, ROW_H, st.ssid, st.ssid_len, DS(TEXT));
        gfx_clip_reset(s);
        int iy = p.current_y + (ROW_H - ICON12) / 2;
        if (joined) {
            icon12(s, "tick", right - ICON12, iy, DS(TEXT));
        } else {
            icon10(s, "close", stop_x, p.current_y + (ROW_H - ICON10) / 2, DS(TEXT));
            text(s, GFX_SMALL, busy_x, p.current_y, ROW_H, "Connecting...", DS(DIM));
        }
    }
    if (p.caption_y >= 0) {
        text(s, GFX_SMALL, x + PAD_X, p.caption_y, CAPTION_H, "Nearby", DS(DIM));
    }
    for (unsigned i = 0; i < p.n; i++) {
        const struct c3_wifi_network *n = p.net[i];
        int ry = row_y(&p, i);
        bool asked = (int)i == p.asked;
        if (asked) draw_ask(s, x, ry, x + PAD_X + UI_DS_ICON_TILE + UI_DS_SP4, dark);
        int lx = draw_row(s, x, ry, NULL, n->rssi, DS(LINE), n->security ? ICON10 + UI_DS_SP4 : 0,
                          !asked && hot == WIFI_HIT_NET + (int)i, dark);
        text_n(s, GFX_BODY, lx, ry, ROW_H, n->ssid, n->ssid_len, DS(TEXT));
        gfx_clip_reset(s);
        if (n->security) icon10(s, "lock", right - ICON10, ry + (ROW_H - ICON10) / 2, DS(TEXT));
    }
    if (p.none_y >= 0) {
        text(s, GFX_BODY, x + PAD_X, p.none_y, ROW_H, "No networks found", DS(TEXT));
    }
    if (p.other_y >= 0) {
        int lx = draw_row(s, x, p.other_y, "plus", 0, DS(LINE), 0, hot == WIFI_HIT_OTHER, dark);
        text(s, GFX_BODY, lx, p.other_y, ROW_H, "Other network...", DS(TEXT));
        gfx_clip_reset(s);
    }
    separator(s, x, p.settings_y, dark);
    int lx = draw_row(s, x, p.settings_y, "gear", 0, 0, 0, hot == WIFI_HIT_SETTINGS, dark);
    text(s, GFX_BODY, lx, p.settings_y, ROW_H, "Wi-Fi settings...", DS(TEXT));
    gfx_clip_reset(s);
}
