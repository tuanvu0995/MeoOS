/* USB CDC Ethernet (ECM, Ethernet Control Model): the class descriptors that describe an adapter. Read by
 * usb_cdc_ecm_desc.c, which calls nothing of the kernel, so that tests/host can run it. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "usb.h"

struct ecm_desc {
    uint8_t  data_if;                   /* the data interface, from the Union descriptor */
    uint8_t  data_alt;                  /* its alternate setting with the bulk pair */
    uint8_t  mac_string;                /* iMACAddress of the Ethernet Networking descriptor */
    uint16_t max_segment;               /* wMaxSegmentSize: the largest frame, header included, without CRC */
    struct usb_ep_info in, out;         /* the bulk pair of that setting */
};

/* Find the ECM descriptors of communication interface comm_if in a whole configuration descriptor */
bool ecm_desc_parse(const uint8_t *cfg, unsigned len, uint8_t comm_if, struct ecm_desc *e);
/* The adapter's address from its iMACAddress string descriptor (12 hexadecimal digits in UTF-16). False for a
 * malformed one, and for an address that is all zero or a group address. */
bool ecm_mac_parse(const uint8_t *s, unsigned len, uint8_t mac[6]);
