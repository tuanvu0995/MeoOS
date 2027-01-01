/* A HID report descriptor, reduced to the fields a keyboard or a mouse reports: modifiers, key array,
 * buttons, X, Y and wheel (HID 1.11, 6.2.2). Everything else is skipped over by its size. The input comes from
 * the device, so every size and offset is bounded. */
#include <string.h>
#include "hidmap.h"

#define PAGE_DESKTOP    0x01
#define PAGE_KEYBOARD   0x07
#define PAGE_BUTTON     0x09
#define MAX_BITS        1024        /* a report longer than this is not a keyboard or mouse */
#define MAX_USAGES      8

struct parser {
    uint16_t page, usages[MAX_USAGES], usage_min;
    int nusage;
    uint32_t size, count;
    uint8_t id;
    struct { uint8_t id; uint16_t bits; } pos[8];   /* bits used so far, per report id */
    int npos;
};

static void add(struct hid_map *m, const struct parser *s, uint8_t kind, uint32_t offset, uint8_t count, uint16_t usage)
{
    if (m->n == HID_FIELDS_MAX || !s->size || s->size > 16) return;
    m->f[m->n++] = (struct hid_field){ .report_id = s->id, .kind = kind, .size = (uint8_t)s->size,
                                       .count = count, .offset = (uint16_t)offset, .usage = usage };
}

static void input(struct hid_map *m, struct parser *s, uint32_t flags)
{
    int i = 0;
    while (i < s->npos && s->pos[i].id != s->id) i++;
    if (i == s->npos) {
        if (s->npos == 8) return;
        s->pos[s->npos].id = s->id;
        s->pos[s->npos++].bits = 0;
    }
    uint32_t off = s->pos[i].bits;
    if (s->size > MAX_BITS || s->count > MAX_BITS || off + (uint64_t)s->size * s->count > MAX_BITS) {
        s->pos[i].bits = MAX_BITS;
        return;
    }
    s->pos[i].bits = (uint16_t)(off + s->size * s->count);
    if (flags & 1) return;                              /* constant: padding */
    bool variable = flags & 2;
    if (s->page == PAGE_KEYBOARD) {
        if (!variable && s->size == 8) add(m, s, HID_F_KEYS, off, (uint8_t)(s->count < 6 ? s->count : 6), 0);
        else if (variable && s->size == 1 && s->usage_min == 0xE0 && s->count <= 8)
            add(m, s, HID_F_MODIFIERS, off, (uint8_t)s->count, 0xE0);
    } else if (s->page == PAGE_BUTTON && variable && s->size == 1 && s->usage_min == 1) {
        add(m, s, HID_F_BUTTONS, off, (uint8_t)(s->count < 8 ? s->count : 8), 1);
    } else if (s->page == PAGE_DESKTOP && variable) {
        for (uint32_t k = 0; k < s->count && k < MAX_USAGES; k++) {
            if (!s->nusage) break;
            uint16_t u = s->usages[k < (uint32_t)s->nusage ? k : (uint32_t)s->nusage - 1];
            uint8_t kind = u == 0x30 ? HID_F_X : u == 0x31 ? HID_F_Y : u == 0x38 ? HID_F_WHEEL : 0;
            if (kind) add(m, s, kind, off + k * s->size, 1, u);
        }
    }
}

void hid_parse(struct hid_map *m, const uint8_t *d, size_t len)
{
    struct parser s;
    memset(&s, 0, sizeof s);
    m->n = 0;
    for (size_t i = 0; i < len; ) {
        uint8_t b = d[i];
        if (b == 0xFE) {                                /* long item: skip */
            if (i + 2 >= len) return;
            i += 3u + d[i + 1];
            continue;
        }
        size_t n = (b & 3) == 3 ? 4 : b & 3;
        if (i + 1 + n > len) return;
        uint32_t v = 0;
        for (size_t k = 0; k < n; k++) v |= (uint32_t)d[i + 1 + k] << (8 * k);
        i += 1 + n;
        switch (b & 0xFC) {
        case 0x04: s.page = (uint16_t)v; break;
        case 0x74: s.size = v; break;
        case 0x94: s.count = v; break;
        case 0x84: s.id = (uint8_t)v; break;
        case 0x08: if (s.nusage < MAX_USAGES) s.usages[s.nusage++] = (uint16_t)v; break;
        case 0x18: s.usage_min = (uint16_t)v; break;
        case 0x80: input(m, &s, v); /* fall through */
        case 0x90: case 0xB0: case 0xA0: case 0xC0:     /* a main item ends the local state */
            s.nusage = 0;
            s.usage_min = 0;
            break;
        default: break;
        }
    }
}

static int32_t bits(const uint8_t *d, size_t len, uint32_t offset, uint8_t size)
{
    uint32_t v = 0;
    for (uint8_t i = 0; i < size; i++, offset++)
        if (offset / 8 < len) v |= (uint32_t)((d[offset / 8] >> (offset % 8)) & 1) << i;
    return (int32_t)v;
}

static int16_t relative(const uint8_t *d, size_t len, const struct hid_field *f)
{
    int32_t v = bits(d, len, f->offset, f->size);
    if (f->size > 1 && (v >> (f->size - 1)) & 1) v -= (int32_t)1 << f->size;
    return (int16_t)v;
}

bool hid_decode(const struct hid_map *m, uint8_t report_id, const uint8_t *d, size_t len, struct bt_input *out)
{
    memset(out, 0, sizeof *out);
    for (int i = 0; i < m->n; i++) {
        const struct hid_field *f = &m->f[i];
        if (f->report_id != report_id) continue;
        if (f->kind == HID_F_KEYS || f->kind == HID_F_MODIFIERS) out->kind = BT_INPUT_KEYBOARD;
        else out->kind = BT_INPUT_MOUSE;
        for (uint8_t k = 0; k < f->count; k++) {
            if (f->kind == HID_F_KEYS) out->keys[k] = (uint8_t)bits(d, len, f->offset + 8u * k, 8);
            else if (f->kind == HID_F_MODIFIERS) out->modifiers |= (uint8_t)(bits(d, len, f->offset + k, 1) << k);
            else if (f->kind == HID_F_BUTTONS) out->buttons |= (uint8_t)(bits(d, len, f->offset + k, 1) << k);
        }
        if (f->kind == HID_F_X) out->dx = relative(d, len, f);
        else if (f->kind == HID_F_Y) out->dy = relative(d, len, f);
        else if (f->kind == HID_F_WHEEL) out->wheel = relative(d, len, f);
    }
    return out->kind != 0;
}
