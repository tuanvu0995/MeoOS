/* A USB boot mouse read in report protocol: for mice that move in more than 8 bits, whose reports may keep that
 * layout even in boot protocol. No hardware access: usb_hid.c does the transfers. */
#pragma once
#include "hidmap.h"

#define USB_HID_REPORT_MAX  64      /* the longest mouse report that is read, with its id */

struct usb_hid_mouse {
    struct hid_map map;             /* n is 0 while the mouse is a boot mouse */
    uint8_t  report_id;             /* the report that has X and Y; 0: the device uses no report ids */
    uint16_t bytes;                 /* of that report, with its id, up to the last field that is read */
};

/* True if report protocol should be used: the descriptor has X and Y in one report, one of them wider than the
 * boot protocol's 8 bits, and that report is not longer than USB_HID_REPORT_MAX. */
bool usb_hid_mouse_map(struct usb_hid_mouse *m, const uint8_t *desc, size_t len);
/* report: as received. False: not the mouse's report (another report id on the same endpoint), or empty. */
bool usb_hid_mouse_report(const struct usb_hid_mouse *m, const uint8_t *report, size_t len, struct bt_input *out);
