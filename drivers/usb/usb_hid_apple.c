/* See usb_hid_apple.h. No USB and no state of the driver here. */
#include "usb_hid_apple.h"
#include <string.h>

bool apple_wellspring9(uint16_t vendor, uint16_t product)
{
    return vendor == APPLE_VENDOR && product >= 0x0272 && product <= 0x0274;
}

/* ---- keyboard ---- */

static uint32_t bits(const uint8_t *r, unsigned bit, unsigned size)
{
    uint32_t v = 0;
    for (unsigned k = 0; k < size; k++) v |= (uint32_t)(r[(bit + k) / 8] >> ((bit + k) % 8) & 1) << k;
    return v;
}

#define MAX_IDS 8

/* HID 1.11 section 6.2.2: short items only (a long item is skipped). Global items: usage page 0x04, report size
 * 0x74, report ID 0x84, report count 0x94, push/pop are not followed. Local: usage 0x08, minimum 0x18, maximum
 * 0x28. Main: input 0x80. */
bool apple_kbd_layout(const uint8_t *d, unsigned len, struct apple_kbd_layout *l)
{
    uint32_t page = 0, size = 0, count = 0, usages[16], umin = 0, umax = 0;
    unsigned nusage = 0, id = 0, nids = 0;
    struct { uint8_t id; uint16_t bits; } at[MAX_IDS] = { 0 };    /* bits of input so far in each report */
    struct apple_kbd_layout kb[MAX_IDS];
    bool mods[MAX_IDS] = { false };
    memset(kb, 0, sizeof(kb));
    nids = 1;
    for (unsigned o = 0; o < len; ) {
        uint8_t h = d[o];
        if (h == 0xfe) {                                    /* long item */
            if (o + 1 >= len) break;
            o += 3u + d[o + 1];
            continue;
        }
        unsigned n = (h & 3) == 3 ? 4 : h & 3;
        if (o + 1 + n > len) break;
        uint32_t v = 0;
        for (unsigned k = 0; k < n; k++) v |= (uint32_t)d[o + 1 + k] << (8 * k);
        o += 1 + n;
        unsigned cur = 0;
        while (cur < nids && at[cur].id != id) cur++;
        switch (h & 0xfc) {
        case 0x04: page = v; break;
        case 0x74: size = v; break;
        case 0x94: count = v; break;
        case 0x84:
            id = v & 0xff;
            for (cur = 0; cur < nids && at[cur].id != id; cur++) { }
            if (cur == nids && nids < MAX_IDS) { at[nids].id = (uint8_t)id; at[nids].bits = 0; nids++; }
            break;
        case 0x08: if (nusage < 16) usages[nusage++] = n == 4 ? v : page << 16 | v; break;
        case 0x18: umin = n == 4 ? v : page << 16 | v; break;
        case 0x28: umax = n == 4 ? v : page << 16 | v; break;
        case 0x80:
            if (cur < nids && size && size <= 32 && count && count <= 256) {
                bool constant = v & 1, variable = v & 2;
                struct apple_kbd_layout *k = &kb[cur];
                unsigned start = at[cur].bits;
                if (!constant && variable) {
                    for (unsigned f = 0; f < count; f++) {
                        uint32_t u = f < nusage ? usages[f] : nusage ? usages[nusage - 1] : umin + f;
                        unsigned bit = start + f * size;
                        if (u == 0x700e0 && size == 1 && count >= 8) { k->mods_bit = (uint16_t)bit; mods[cur] = true; }
                        uint32_t up = u >> 16;
                        if ((u & 0xffff) == 3 && (up == 0x00ff || up == 0xff00 || up == 0xff01) && !k->fn_size && size <= 8) {
                            k->fn_bit = (uint16_t)bit;
                            k->fn_size = (uint8_t)size;
                        }
                    }
                } else if (!constant && (umin >> 16) == 7 && size == 8 && !k->nkeys && umax > umin) {
                    k->keys_bit = (uint16_t)start;
                    k->nkeys = (uint8_t)(count < 255 ? count : 255);
                }
                at[cur].bits = (uint16_t)(start + size * count);
            }
            break;
        }
        if ((h & 0x0c) == 0) {                              /* a main item ends the local items */
            nusage = 0;
            umin = umax = 0;
        }
    }
    for (unsigned c = 0; c < nids; c++) {
        struct apple_kbd_layout *k = &kb[c];
        if (!mods[c] || k->nkeys < 6) continue;
        k->id = at[c].id;
        k->bytes = (uint16_t)((at[c].bits + 7) / 8 + (k->id ? 1 : 0));
        *l = *k;
        return true;
    }
    return false;
}

bool apple_kbd_report(const struct apple_kbd_layout *l, const uint8_t *r, unsigned n, uint8_t boot[8], bool *fn)
{
    if (n < l->bytes || (l->id && r[0] != l->id)) return false;
    if (l->id) r++;
    boot[0] = (uint8_t)bits(r, l->mods_bit, 8);
    boot[1] = 0;
    for (unsigned k = 0; k < 6; k++) boot[2 + k] = (uint8_t)bits(r, l->keys_bit + 8 * k, 8);
    *fn = l->fn_size && bits(r, l->fn_bit, l->fn_size);
    return true;
}

/* evdev codes (linux/input-event-codes.h) */
static uint16_t other(uint16_t key)
{
    static const uint16_t map[][2] = {
        { 59, 224 }, { 60, 225 },                   /* F1, F2: brightness down, up */
        { 65, 165 }, { 66, 164 }, { 67, 163 },      /* F7, F8, F9: previous, play/pause, next */
        { 68, 113 }, { 87, 114 }, { 88, 115 },      /* F10, F11, F12: mute, volume down, up */
        { 14, 111 }, { 28, 110 },                   /* with Fn: backspace delete, return insert, */
        { 103, 104 }, { 108, 109 }, { 105, 102 }, { 106, 107 },   /* up page up, down page down, left home, right end */
    };
    for (unsigned k = 0; k < sizeof(map) / sizeof(map[0]); k++) if (map[k][0] == key) return map[k][1];
    return 0;
}

static bool fkey(uint16_t key) { return (key >= 59 && key <= 68) || key == 87 || key == 88; }

uint16_t apple_fn_key(struct apple_fn *s, uint8_t usage, uint16_t key, bool down)
{
    uint8_t *b = &s->other[usage / 8], bit = (uint8_t)(1u << usage % 8);
    uint16_t o = other(key);
    if (!down) {                                    /* released as it was pressed, whatever Fn does now */
        bool was = *b & bit;
        *b &= (uint8_t)~bit;
        return was ? o : key;
    }
    if (!o || (fkey(key) ? s->fn != s->fkeys : !s->fn)) return key;  /* F-keys change without Fn (fkeys: with it), the others with it */
    *b |= bit;
    return o;
}

/* ---- trackpad ---- */

/* bcm5974.c, type 4: a 46-byte header, the button in byte 31, then one struct tp_finger of 30 bytes per finger
 * that starts 2 bytes later (tp_delta): 14 little-endian 16-bit fields, origin abs_x abs_y rel_x rel_y tool_major
 * tool_minor orientation touch_major touch_minor unused[2] pressure multi */
#define HEADER      46
#define FSIZE       30
#define DELTA       2
#define BUTTON      31
#define F_X         2
#define F_Y         4
#define F_TOUCH     16
#define Y_SUM       (-203 + 6803)      /* y is reversed: ymin + ymax - raw (bcm5974.c, report_finger_data) */

static int16_t le16(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }

int bcm5974_fingers(const uint8_t *r, unsigned n, struct bcm5974_finger *f, int max, bool *pressed)
{
    if (n < HEADER || (n - HEADER) % FSIZE) return -1;
    int got = 0;
    for (unsigned k = 0; k < (n - HEADER) / FSIZE; k++) {
        const uint8_t *p = r + HEADER + DELTA + k * FSIZE;
        if (!le16(p + F_TOUCH)) continue;           /* a finger that has left */
        if (got < max) f[got] = (struct bcm5974_finger){ le16(p + F_X), (int16_t)(Y_SUM - le16(p + F_Y)) };
        got++;
    }
    *pressed = r[BUTTON] != 0;
    return got;
}

#define TAP_MS          180         /* a tap is shorter */
#define TAP2_MS         250         /* with two fingers, which do not leave at once */
#define TAP_UNITS       150         /* and moves less */
#define CLICK_SLOP       80         /* pressing the pad rolls the finger: this much movement does not move the pointer */
#define THUMB_Y        5300         /* the near edge of the pad */
#define THUMB_GAP      1500         /* a thumb lies this far below every other finger */
#define SWIPE_UNITS    1200

static int iabs(int v) { return v < 0 ? -v : v; }

/* The fingers of f without a resting thumb, into out; returns how many */
static int without_thumb(const struct bcm5974_finger *f, int n, struct bcm5974_finger *out)
{
    int low = 0, got = 0;
    for (int k = 1; k < n; k++) if (f[k].y > f[low].y) low = k;
    bool thumb = n >= 2 && f[low].y > THUMB_Y;
    for (int k = 0; k < n; k++) if (k != low && f[low].y - f[k].y < THUMB_GAP) thumb = false;
    for (int k = 0; k < n; k++) if (!thumb || k != low) out[got++] = f[k];
    return got;
}

static uint16_t swipe(int x, int y)
{
    if (iabs(x) >= iabs(y)) return iabs(x) < SWIPE_UNITS ? 0 : x > 0 ? TRACKPAD_CODE_SWIPE_RIGHT : TRACKPAD_CODE_SWIPE_LEFT;
    return iabs(y) < SWIPE_UNITS ? 0 : y > 0 ? TRACKPAD_CODE_SWIPE_DOWN : TRACKPAD_CODE_SWIPE_UP;
}

void bcm5974_step(struct bcm5974_pad *p, const struct bcm5974_finger *all, int count, bool pressed, uint32_t ms, struct trackpad_touch *m)
{
    struct bcm5974_finger f[BCM5974_PAD_FINGERS];
    int n = without_thumb(all, count > BCM5974_PAD_FINGERS ? BCM5974_PAD_FINGERS : count, f);
    memset(m, 0, sizeof(*m));
    if (!p->n && n) {                               /* a touch begins */
        p->touch_ms = ms;
        p->travel = p->swipe_x = p->swipe_y = 0;
        p->tap = !pressed;
        p->most = 0;
        p->scrolled = p->swiped = false;
    }
    if (n > p->most) p->most = (uint8_t)n;
    if (!n && p->n && p->tap && !pressed && p->most <= 2 && p->travel <= TAP_UNITS
        && ms - p->touch_ms <= (p->most == 2 ? TAP2_MS : TAP_MS))
        m->gesture = p->most == 2 ? TRACKPAD_CODE_TAP2 : TRACKPAD_CODE_TAP;
    if (pressed && !p->pressed) { p->buttons = n == 2 ? 2 : 1; p->slop = 0; p->tap = false; }
    if (!pressed) p->buttons = 0;
    p->pressed = pressed;
    m->buttons = p->buttons;
    m->touch = n > 0;
    m->scrolling = n == 2 && !pressed && p->most == 2;
    if (n && n == p->n && count == p->count) {      /* the same fingers as before: they moved */
        int dx = 0, dy = 0, far = 0;
        if (pressed) {                              /* one finger clicks, another drags: the one that moves */
            for (int k = 0; k < n; k++) {
                int x = f[k].x - p->last[k].x, y = f[k].y - p->last[k].y;
                if (iabs(x) + iabs(y) > far) { far = iabs(x) + iabs(y); dx = x; dy = y; }
            }
        } else {
            for (int k = 0; k < n; k++) { dx += f[k].x - p->last[k].x; dy += f[k].y - p->last[k].y; }
            dx /= n;
            dy /= n;
        }
        p->travel += iabs(dx) + iabs(dy);
        if (pressed) {
            if (p->slop < CLICK_SLOP) p->slop += iabs(dx) + iabs(dy);
            else { m->dx = dx; m->dy = dy; }
        } else if (p->most >= 3) {                  /* a swipe, once; nothing else moves until every finger has left */
            p->swipe_x += dx;
            p->swipe_y += dy;
            if (!p->swiped && n >= 3 && (m->gesture = swipe(p->swipe_x, p->swipe_y))) p->swiped = true;
        } else if (n == 2) {
            m->scroll = -dy;
            if (p->travel > TAP_UNITS) p->scrolled = true;
        } else if (!p->scrolled) {
            m->dx = dx;
            m->dy = dy;
        }
    }
    for (int k = 0; k < n; k++) p->last[k] = f[k];
    p->n = (uint8_t)n;
    p->count = (uint8_t)count;
}
