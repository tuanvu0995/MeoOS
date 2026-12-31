/* The MT7601U driver's own state and the register access its files share (usb_mt7601u.c, usb_mt7601u_phy.c).
 * One adapter at a time. Every function here does USB transfers: call it from a task, without the USB lock
 * (each transfer takes it). They return 0 or a negative value; once the adapter is unplugged, all fail. */
#pragma once
#include "usb_mt7601u.h"

struct usb_dev;

struct mtu {
    struct usb_dev *usb;                /* NULL: none. Changed under the USB lock only. */
    uint8_t  in_data, in_cmd, out_cmd, out_data;
    uint8_t  seq;                       /* of the last command that wanted an answer */
    uint8_t  channel;                   /* 0 until the first is set */
    uint8_t *reg, *cmd, *answer;        /* transfer buffers */
    struct mtu_cal cal;
};
extern struct mtu mtu;

int mtu_rr(uint32_t reg, uint32_t *val);
int mtu_wr(uint32_t reg, uint32_t val);
int mtu_rmw(uint32_t reg, uint32_t mask, uint32_t val);       /* the bits in mask become val */
int mtu_poll(uint32_t reg, uint32_t mask, uint32_t want, unsigned ms);
int mtu_wr_fce(uint32_t reg, uint32_t val);
/* MCU commands */
int mtu_command(uint8_t cmd, const uint8_t *payload, size_t len, bool answer);
int mtu_burst(uint32_t reg, const uint32_t *val, unsigned n);  /* consecutive registers of the MAC */
struct mtu_pair { uint32_t reg, val; };
int mtu_pairs(uint32_t space, const struct mtu_pair *p, unsigned n);  /* space: MT_MEM_* */
int mtu_calibrate(uint8_t what, uint32_t param);
/* the firmware (usb_mt7601u.c) */
int mtu_load_firmware(void);

/* usb_mt7601u_phy.c: from power-on to a receiving radio, and the channel */
int mtu_hw_start(void);
int mtu_set_channel(unsigned channel);
