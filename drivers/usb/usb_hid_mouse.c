/* See usb_hid_mouse.h. */
#include <string.h>
#include "usb_hid_mouse.h"

static const struct hid_field *field(const struct hid_map *m, uint8_t kind)
{
    for (int i = 0; i < m->n; i++)
        if (m->f[i].kind == kind) return &m->f[i];
    return NULL;
}

bool usb_hid_mouse_map(struct usb_hid_mouse *m, const uint8_t *desc, size_t len)
{
    memset(m, 0, sizeof(*m));
    hid_parse(&m->map, desc, len);
    const struct hid_field *x = field(&m->map, HID_F_X), *y = field(&m->map, HID_F_Y);
    if (!x || !y || x->report_id != y->report_id || (x->size <= 8 && y->size <= 8)) return false;
    unsigned bits = 0;
    for (int i = 0; i < m->map.n; i++) {
        const struct hid_field *f = &m->map.f[i];
        unsigned end = f->offset + (unsigned)f->size * f->count;
        if (f->report_id == x->report_id && end > bits) bits = end;
    }
    m->report_id = x->report_id;
    m->bytes = (uint16_t)((bits + 7) / 8 + (x->report_id ? 1 : 0));
    return m->bytes <= USB_HID_REPORT_MAX;
}

bool usb_hid_mouse_report(const struct usb_hid_mouse *m, const uint8_t *report, size_t len, struct bt_input *out)
{
    if (m->report_id) {
        if (!len || report[0] != m->report_id) return false;
        report++;
        len--;
    }
    return len && hid_decode(&m->map, m->report_id, report, len, out) && out->kind == BT_INPUT_MOUSE;
}
