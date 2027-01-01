/* Apple's built-in keyboard and trackpad on USB (MacBook Pro 2015: 05ac:0272-0274, "wellspring 9"): the parts
 * without USB and without state of the driver, for drivers/usb/usb_hid.c. Linux is the reference:
 * drivers/hid/hid-apple.c for the Fn key, drivers/input/mouse/bcm5974.c for the trackpad. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define APPLE_VENDOR    0x05ac
/* One of the products with this keyboard and trackpad (bcm5974.c: WELLSPRING9 ANSI, ISO, JIS) */
bool apple_wellspring9(uint16_t vendor, uint16_t product);

/* ---- keyboard: report protocol ---- */
/* Where a keyboard's input report carries its keys, from the report descriptor. Bit offsets count from the
 * first byte after the report ID. */
struct apple_kbd_layout {
    uint8_t  id;            /* report ID, 0: the device uses none */
    uint8_t  nkeys;         /* the key array: nkeys usages of 8 bits (the first 6 are used) */
    uint16_t bytes;         /* the whole report, its ID included */
    uint16_t mods_bit;      /* 8 modifier bits, usages e0..e7 */
    uint16_t keys_bit;
    uint16_t fn_bit;        /* the Fn key: fn_size bits, set while it is down */
    uint8_t  fn_size;       /* 0: the report has no Fn key */
};
/* False: no input report with both modifier bits and a key array */
bool apple_kbd_layout(const uint8_t *desc, unsigned len, struct apple_kbd_layout *l);
/* One input report as a boot report (8 bytes) and the state of Fn. False: another report, or too short. */
bool apple_kbd_report(const struct apple_kbd_layout *l, const uint8_t *r, unsigned n, uint8_t boot[8], bool *fn);

/* Fn as macOS has it by default (hid-apple.c, apple_fn_keys, fnmode 1): F1/F2 brightness down/up, F7/F8/F9
 * previous/play-pause/next, F10 mute, F11/F12 volume down/up, and with Fn the plain F-key. Fn with the arrows is
 * page up, page down, home and end, with backspace delete, with return insert. F3-F6 stay plain keys. */
struct apple_fn {
    bool    fn;             /* Fn is down now */
    uint8_t other[32];      /* bit per HID usage: pressed as its other code, so released as that one too */
};
/* The evdev code for a key (key: its plain code) that goes down or up */
uint16_t apple_fn_key(struct apple_fn *s, uint8_t usage, uint16_t key, bool down);

/* ---- trackpad: wellspring mode (bcm5974.c, type 4) ---- */
#define BCM5974_EP          0x83    /* interrupt IN endpoint of the finger reports */
#define BCM5974_REPORT      526     /* the longest report: header and 16 fingers */
#define BCM5974_FINGERS     16
/* The mode switch (bcm5974_wellspring_mode): read feature report 2 of interface 2 (GET_REPORT), set byte 1 to 1
 * and write it back (SET_REPORT) */
#define BCM5974_MODE_VALUE  0x0302
#define BCM5974_MODE_INDEX  2
#define BCM5974_MODE_LEN    2
#define BCM5974_MODE_BYTE   1
#define BCM5974_MODE_ON     0x01

struct bcm5974_finger { int16_t x, y; };    /* pad units; y grows toward the user, as bcm5974.c reports it */
/* The fingers that touch (touch_major not 0), the first max of them into f; *pressed: the pad is clicked.
 * Returns how many touch, or -1 for what is no finger report (the 2-byte answer to the mode switch, a bad length). */
int bcm5974_fingers(const uint8_t *r, unsigned n, struct bcm5974_finger *f, int max, bool *pressed);

/* From fingers to a pointer: one finger moves it, two scroll (the wheel), a click is the left button and a click
 * with two fingers the right one; a short touch of one finger that does not move is a tap (a left click). While
 * the pad is pressed the finger that moves most moves the pointer, so a thumb can click and another finger drag. */
struct bcm5974_pad {
    uint8_t  n;             /* fingers in the last report */
    uint8_t  buttons;       /* what is held: bit 0 left, bit 1 right */
    bool     pressed, tap;  /* tap: the touch may still be a tap */
    struct bcm5974_finger last[2];
    int      rx, ry, rs;    /* movement and scrolling not yet sent */
    uint32_t touch_ms;      /* when the touch began */
    int      travel;        /* how far it has moved since */
};
struct bcm5974_move {
    int     dx, dy, wheel;  /* relative movement (mouse counts) and wheel steps (positive: away from the user) */
    uint8_t buttons;        /* bit 0 left, bit 1 right */
    bool    tap;            /* a left click (press and release) before the rest */
};
/* One finger report; ms: a clock in milliseconds */
void bcm5974_step(struct bcm5974_pad *p, const struct bcm5974_finger *f, int n, bool pressed, uint32_t ms, struct bcm5974_move *m);
