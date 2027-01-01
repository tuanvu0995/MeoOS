/* A HID report descriptor, reduced to what a keyboard or a mouse reports, and the reading of one report with it
 * (lib/hidmap.c). Used for Bluetooth LE devices (lib/bt/gatt.c) and USB mice (drivers/usb/usb_hid_mouse.c).
 * No allocation, no state outside struct hid_map. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "bt.h"                     /* struct bt_input: one decoded report */

#define HID_FIELDS_MAX      16

enum hid_field_kind { HID_F_MODIFIERS = 1, HID_F_KEYS, HID_F_BUTTONS, HID_F_X, HID_F_Y, HID_F_WHEEL };

struct hid_field {
    uint8_t  report_id, kind, size, count;  /* size in bits; count: elements of an array or bit set */
    uint16_t offset;                        /* in bits from the start of the report, without the id */
    uint16_t usage;                         /* first usage of a bit set */
};

struct hid_map {
    struct hid_field f[HID_FIELDS_MAX];
    int n;
};

void hid_parse(struct hid_map *m, const uint8_t *d, size_t len);
/* d: the report without its id byte. false: the report id is not known to the map */
bool hid_decode(const struct hid_map *m, uint8_t report_id, const uint8_t *d, size_t len, struct bt_input *out);
