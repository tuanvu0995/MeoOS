/* Vendor setup for Broadcom Bluetooth controllers: loads a firmware patch (a .hcd file) into RAM. The file is
 * the vendor's and is never part of this source tree; without one the controller runs what is in its ROM.
 * See docs/bluetooth.md. */
#pragma once
#include "bt_hci.h"

#define BT_BCM_VENDOR_ID 0x0a5c

/* The transport's vendor_data: fill fw and len (NULL, 0: no patch), zero the rest before every open */
struct bt_bcm {
    const uint8_t *fw;          /* the .hcd file: HCI commands, one after the other; valid until setup ends */
    size_t len;
    size_t off;                 /* for the setup */
    int step;
};

extern const struct bt_vendor bt_bcm_vendor;
