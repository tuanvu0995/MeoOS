/* Vendor setup for Broadcom Bluetooth controllers: loads a firmware patch (a .hcd file) into RAM. The file is
 * the vendor's and is never part of this source tree; without one the controller runs what is in its ROM.
 * See docs/drivers/bluetooth.md. */
#pragma once
#include "bt_hci.h"

#define BT_BCM_VENDOR_ID 0x0a5c

/* The transport's vendor_data: zero it and fill fw and len (NULL, 0: no patch) before every open. The setup
 * also reads what the adapter says about itself, before and after the patch (Linux: btbcm.c). */
struct bt_bcm {
    const uint8_t *fw;          /* the .hcd file: HCI commands, one after the other; valid until setup ends */
    size_t len;
    size_t off;                 /* for the setup */
    int step;
    bool patched;               /* the file was sent */
    uint8_t hci_ver;            /* from Read Local Version Information, after the patch if there was one */
    uint16_t hci_rev, subver;   /* subver names the chip (bt_bcm_chip) */
    char name[249];             /* from Read Local Name */
};

extern const struct bt_vendor bt_bcm_vendor;

/* The chip a Broadcom USB adapter's LMP subversion stands for (Linux: bcm_usb_subver_table), or NULL */
const char *bt_bcm_chip(uint16_t subver);

/* A patch file for this adapter, as Linux names them in brcm/: "<chip>-vvvv-pppp.hcd" (BCM20703A1-05ac-8290.hcd),
 * or the generic "BCM-vvvv-pppp.hcd". 2: a chip's own file, 1: the generic one, 0: not for this adapter. */
int bt_bcm_fw_file(const char *file, uint16_t vendor, uint16_t product);
