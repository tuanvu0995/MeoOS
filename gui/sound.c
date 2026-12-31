/* The sound control of the bar: see sound_gui.h. Everything here runs in the display server and only reads the
 * audio task's last look at the outputs and writes settings, so nothing waits for the hardware. */
#include "kernel.h"
#include "sound_gui.h"

#ifdef CONFIG_AUDIO

#include "audio.h"
#include "media.h"
#include "media_gui.h"
#include "settings.h"
#include "string.h"
#include "uitheme.h"
#include "icons.h"

#define DS(n) (dark ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

#define PAD_Y       4               /* above the first row and below the last */
#define PAD_X       (UI_DS_BORDER + 8)  /* from the popup's outer edge: the border and 8 px */
#define SEP_H       9               /* a 1 px line with 4 px above and below */
#define VOLUME_H    28
#define SONG_H      44
#define CAPTION_H   20
#define ROW_H       24
#define MUTE_BOX    16
#define PERCENT_W   28
#define STEP        5

static int volume(void) { return setting_get_int("sound.output.volume", AUDIO_DEFAULT_VOLUME); }
static bool muted(void) { return setting_get_int("sound.output.mute", 0) != 0; }

/* The outputs that can be chosen: those with something plugged in */
static int outputs(struct audio_port out[AUDIO_PORT_MAX])
{
    struct audio_port all[AUDIO_PORT_MAX];
    int n = audio_ports(all, AUDIO_PORT_MAX), k = 0;
    for (int i = 0; i < n; i++)
        if (all[i].plugged) out[k++] = all[i];
    return k;
}

bool sound_gui_present(void) { return true; }

const char *sound_cell_icon(bool *red)
{
    struct audio_port p[AUDIO_PORT_MAX];
    *red = !outputs(p);
    if (*red) return "nosound";
    if (muted()) return "spkmute";
    int v = volume();
    return !v ? "spk0" : v <= 50 ? "spk1" : "spk2";
}

/* A new volume also ends the mute: the change is meant to be heard */
static void set_volume(int v)
{
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    if (muted()) setting_set_int("sound.output.mute", 0);
    if (v != volume()) setting_set_int("sound.output.volume", v);
}

void sound_volume_step(int dir) { set_volume(volume() + (dir > 0 ? STEP : -STEP)); }
void sound_mute_toggle(void) { setting_set_int("sound.output.mute", !muted()); }

/* ---- places ---- */

struct places { int volume_y, song_y, caption_y, rows_y, note_y, settings_y, h, n; struct audio_port port[AUDIO_PORT_MAX]; };

static void places(struct places *p, int y)
{
    p->n = outputs(p->port);
    int at = y + PAD_Y;
    p->volume_y = at, at += VOLUME_H + SEP_H;
    p->song_y = p->caption_y = p->rows_y = p->note_y = -1;
    if (!p->n) {
        p->note_y = at, at += ROW_H + SEP_H;
    } else {
        if (media_shown()) p->song_y = at, at += SONG_H + SEP_H;
        p->caption_y = at, at += CAPTION_H;
        p->rows_y = at, at += p->n * ROW_H + SEP_H;
    }
    p->settings_y = at, at += ROW_H;
    p->h = at + PAD_Y + UI_DS_BORDER - y;
}

int sound_popup_height(void)
{
    struct places p;
    places(&p, 0);
    return p.h;
}

/* The slider: between the mute button and the percent figure */
static void track(int x, int *left, int *w)
{
    *left = x + PAD_X + MUTE_BOX + UI_DS_SP4;
    *w = x + SOUND_POPUP_W - PAD_X - PERCENT_W - UI_DS_SP4 - *left;
}

/* ---- input ---- */

int sound_popup_at(int x, int y, int px, int py)
{
    struct places p;
    places(&p, y);
    if (px < x || px >= x + SOUND_POPUP_W || py < y || py >= y + p.h) return SOUND_HIT_NONE;
    if (py >= p.volume_y && py < p.volume_y + VOLUME_H) {
        if (!p.n) return SOUND_HIT_NONE;
        int left, w;
        track(x, &left, &w);
        if (px < x + PAD_X + MUTE_BOX) return SOUND_HIT_MUTE;
        return px >= left - UI_DS_SLIDER_KNOB / 2 && px < left + w + UI_DS_SLIDER_KNOB / 2 ? SOUND_HIT_SLIDER : SOUND_HIT_NONE;
    }
    if (p.song_y >= 0 && py >= p.song_y && py < p.song_y + SONG_H) {
        uint32_t b = media_row_button(x + PAD_X, p.song_y + (SONG_H - MEDIA_ROW_H) / 2, SOUND_POPUP_W - 2 * PAD_X, px, py);
        return b ? SOUND_HIT_MEDIA + (int)b : SOUND_HIT_SONG;
    }
    if (p.rows_y >= 0 && py >= p.rows_y && py < p.rows_y + p.n * ROW_H) return SOUND_HIT_PORT + p.port[(py - p.rows_y) / ROW_H].id;
    if (py >= p.settings_y && py < p.settings_y + ROW_H) return SOUND_HIT_SETTINGS;
    return SOUND_HIT_NONE;
}

void sound_popup_drag(int x, int px)
{
    int left, w;
    track(x, &left, &w);
    set_volume(((px - left) * 100 + w / 2) / w);
}

void sound_popup_press(int hit, int x, int px)
{
    if (hit == SOUND_HIT_MUTE) sound_mute_toggle();
    else if (hit == SOUND_HIT_SLIDER) sound_popup_drag(x, px);
    else if (hit >= SOUND_HIT_MEDIA) media_send((uint32_t)(hit - SOUND_HIT_MEDIA));
    else if (hit >= SOUND_HIT_PORT) audio_port_select(hit - SOUND_HIT_PORT);
}

/* ---- drawing ---- */

static void separator(struct gfx_surface *s, int x, int above, bool dark)
{
    gfx_fill(s, x + UI_DS_BORDER, above - SEP_H + (SEP_H - UI_DS_BORDER) / 2, SOUND_POPUP_W - 2 * UI_DS_BORDER, UI_DS_BORDER, DS(LINE));
}

static void text(struct gfx_surface *s, int font, int x, int y, int h, const char *t, uint32_t color)
{
    gfx_text(s, font, x, y + (h - gfx_font_height(font)) / 2, t, color);
}

/* The slider as System Settings draws it: a track with a 1 px outline, filled up to a ringed knob. With no output
 * the fill and the ring are in the line colour; while muted there is no fill. */
static void draw_slider(struct gfx_surface *s, int left, int y, int w, int v, bool none, bool dark)
{
    int ty = y + (VOLUME_H - UI_DS_SLIDER_TRACK) / 2, at = left + v * w / 100;
    gfx_rrect(s, left, ty, w, UI_DS_SLIDER_TRACK, UI_DS_SLIDER_TRACK / 2, DS(LINE));
    gfx_rrect(s, left + UI_DS_BORDER, ty + UI_DS_BORDER, w - 2 * UI_DS_BORDER, UI_DS_SLIDER_TRACK - 2 * UI_DS_BORDER,
              UI_DS_SLIDER_TRACK / 2 - UI_DS_BORDER, DS(SURFACE));
    if ((none || !muted()) && at > left)
        gfx_rrect(s, left, ty, at - left, UI_DS_SLIDER_TRACK, UI_DS_SLIDER_TRACK / 2, none ? DS(LINE) : UI_DS_PINK);
    int k = UI_DS_SLIDER_KNOB, kx = at - k / 2, ky = y + (VOLUME_H - k) / 2;
    gfx_rrect(s, kx, ky, k, k, k / 2, none ? DS(LINE) : DS(DIM));
    gfx_rrect(s, kx + UI_DS_BORDER, ky + UI_DS_BORDER, k - 2 * UI_DS_BORDER, k - 2 * UI_DS_BORDER, k / 2 - UI_DS_BORDER, DS(BG));
}

static void draw_volume(struct gfx_surface *s, int x, const struct places *p, bool dark)
{
    int y = p->volume_y, v = volume(), left, w;
    bool red;
    const char *icon = sound_cell_icon(&red);
    icon12(s, icon, x + PAD_X + (MUTE_BOX - ICON12) / 2, y + (VOLUME_H - ICON12) / 2, red ? DS(TEXT_RED) : DS(TEXT));
    track(x, &left, &w);
    draw_slider(s, left, y, w, v, !p->n, dark);
    char percent[8];
    ksnprintf(percent, sizeof(percent), "%d%%", v);
    text(s, GFX_SMALL, x + SOUND_POPUP_W - PAD_X - gfx_text_width(GFX_SMALL, percent), y, VOLUME_H, percent, DS(DIM));
}

/* A row with an icon in the 16 px column and a label; `end` is kept free at its right end. With a `tile` colour the
 * column is a filled square with a 10 px glyph, without one the icon is drawn at 12 px. */
static void draw_row(struct gfx_surface *s, int x, int y, const char *icon, const char *label, uint32_t tile, int end,
                     bool hot, bool dark)
{
    if (hot) gfx_fill(s, x + UI_DS_BORDER, y, SOUND_POPUP_W - 2 * UI_DS_BORDER, ROW_H, DS(HOVER));
    int tx = x + PAD_X, ty = y + (ROW_H - UI_DS_ICON_TILE) / 2;
    if (tile) {
        gfx_fill(s, tx, ty, UI_DS_ICON_TILE, UI_DS_ICON_TILE, tile);
        icon10(s, icon, tx + (UI_DS_ICON_TILE - ICON10) / 2, ty + (UI_DS_ICON_TILE - ICON10) / 2,
               tile == UI_DS_PINK ? DS(ON_ACCENT) : DS(TEXT));
    } else {
        icon12(s, icon, tx + (UI_DS_ICON_TILE - ICON12) / 2, ty + (UI_DS_ICON_TILE - ICON12) / 2, DS(TEXT));
    }
    int lx = tx + UI_DS_ICON_TILE + UI_DS_SP4;
    gfx_clip(s, lx, y, x + SOUND_POPUP_W - PAD_X - end - lx, ROW_H);
    text(s, GFX_BODY, lx, y, ROW_H, label, DS(TEXT));
    gfx_clip_reset(s);
}

void sound_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot)
{
    struct places p;
    places(&p, y);
    draw_volume(s, x, &p, dark);
    if (p.note_y >= 0) {
        separator(s, x, p.note_y, dark);
        text(s, GFX_BODY, x + PAD_X, p.note_y, ROW_H, "No sound output.", DS(TEXT_RED));
    }
    if (p.song_y >= 0) {
        separator(s, x, p.song_y, dark);
        media_draw_row(s, x + PAD_X, p.song_y + (SONG_H - MEDIA_ROW_H) / 2, SOUND_POPUP_W - 2 * PAD_X, dark,
                       hot >= SOUND_HIT_MEDIA ? (uint32_t)(hot - SOUND_HIT_MEDIA) : 0);
    }
    if (p.rows_y >= 0) {
        separator(s, x, p.caption_y, dark);
        text(s, GFX_SMALL, x + PAD_X, p.caption_y, CAPTION_H, "Output", DS(DIM));
        for (int i = 0; i < p.n; i++) {
            const struct audio_port *o = &p.port[i];
            int ry = p.rows_y + i * ROW_H;
            const char *icon = o->kind == AUDIO_PORT_HEADPHONES ? "headphones" : o->kind == AUDIO_PORT_MONITOR ? "screen" : "speakers";
            const char *name = o->name[0] ? o->name : o->kind == AUDIO_PORT_HEADPHONES ? "Headphones"
                             : o->kind == AUDIO_PORT_MONITOR ? "Monitor" : "Speakers";
            draw_row(s, x, ry, icon, name, o->current ? UI_DS_PINK : DS(SURFACE), ICON12 + UI_DS_SP4,
                     hot == SOUND_HIT_PORT + o->id, dark);
            if (o->current) icon12(s, "tick", x + SOUND_POPUP_W - PAD_X - ICON12, ry + (ROW_H - ICON12) / 2, DS(TEXT));
        }
    }
    separator(s, x, p.settings_y, dark);
    draw_row(s, x, p.settings_y, "gear", "Sound settings...", 0, 0, hot == SOUND_HIT_SETTINGS, dark);
}

bool sound_gui_tick(void)
{
    static uint32_t settings, ports;
    struct audio_port p[AUDIO_PORT_MAX];
    int n = audio_ports(p, AUDIO_PORT_MAX);
    uint32_t now = 1;
    for (int i = 0; i < n; i++)
        now = now * 31 + (uint32_t)(p[i].id << 16 | p[i].plugged << 1 | p[i].current) + (uint8_t)p[i].name[0];
    bool changed = now != ports || settings_version() != settings;
    ports = now;
    settings = settings_version();
    return changed;
}

#else   /* a build without sound */

bool sound_gui_present(void) { return false; }
const char *sound_cell_icon(bool *red) { *red = false; return ""; }
void sound_volume_step(int dir) { (void)dir; }
void sound_mute_toggle(void) { }
int  sound_popup_height(void) { return 0; }
void sound_popup_draw(struct gfx_surface *s, int x, int y, bool dark, int hot) { (void)s; (void)x; (void)y; (void)dark; (void)hot; }
int  sound_popup_at(int x, int y, int px, int py) { (void)x; (void)y; (void)px; (void)py; return SOUND_HIT_NONE; }
void sound_popup_press(int hit, int x, int px) { (void)hit; (void)x; (void)px; }
void sound_popup_drag(int x, int px) { (void)x; (void)px; }
bool sound_gui_tick(void) { return false; }

#endif
