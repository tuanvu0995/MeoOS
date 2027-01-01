/* The pure parts of the Apple keyboard and trackpad driver (drivers/usb/usb_hid_apple.c): the keyboard's report
 * descriptor and reports, the Fn key, and the trackpad's finger reports as Linux's bcm5974.c reads them. */
#include "test.h"
#include "usb_hid_apple.h"
#include <string.h>

/* The keyboard interface of a MacBook Pro (report 1: modifiers, reserved byte, 6 keys, Fn on page 0xff) and a
 * consumer report 9 after it */
static const uint8_t kbd_desc[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
    0x05, 0xff, 0x09, 0x03, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0xc0,
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x09, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
    0x09, 0xe9, 0x09, 0xea, 0x09, 0xe2, 0x81, 0x02, 0xc0,
};

/* A boot-like keyboard without report IDs, Fn as one bit on page 0xff00 before the keys */
static const uint8_t kbd_noid[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x06, 0x00, 0xff, 0x09, 0x03, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x75, 0x07, 0x95, 0x01, 0x81, 0x01,
    0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0xc0,
};

static void layout(void)
{
    SECTION("report descriptor");
    struct apple_kbd_layout l;
    CHECK(apple_kbd_layout(kbd_desc, sizeof(kbd_desc), &l));
    CHECK(l.id == 1 && l.bytes == 10 && l.nkeys == 6);
    CHECK(l.mods_bit == 0 && l.keys_bit == 16 && l.fn_bit == 64 && l.fn_size == 8);

    CHECK(apple_kbd_layout(kbd_noid, sizeof(kbd_noid), &l));
    CHECK(l.id == 0 && l.bytes == 8 && l.mods_bit == 0 && l.fn_bit == 8 && l.fn_size == 1 && l.keys_bit == 16);

    static const uint8_t mouse[] = { 0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
                                     0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0xc0 };
    CHECK(!apple_kbd_layout(mouse, sizeof(mouse), &l));
    CHECK(!apple_kbd_layout(kbd_desc, 20, &l));     /* cut before the keys */
    CHECK(!apple_kbd_layout(NULL, 0, &l));

    SECTION("reports");
    CHECK(apple_kbd_layout(kbd_desc, sizeof(kbd_desc), &l));
    uint8_t boot[8];
    bool fn;
    const uint8_t r1[10] = { 1, 0x02, 0, 0x3a, 0x04, 0, 0, 0, 0, 1 };    /* left shift, F1, a, Fn */
    CHECK(apple_kbd_report(&l, r1, sizeof(r1), boot, &fn));
    CHECK(boot[0] == 0x02 && boot[1] == 0 && boot[2] == 0x3a && boot[3] == 0x04 && boot[4] == 0 && fn);
    const uint8_t r2[10] = { 1, 0, 0, 0x45, 0, 0, 0, 0, 0, 0 };
    CHECK(apple_kbd_report(&l, r2, sizeof(r2), boot, &fn) && boot[2] == 0x45 && !fn);
    const uint8_t consumer[2] = { 9, 1 };
    CHECK(!apple_kbd_report(&l, consumer, sizeof(consumer), boot, &fn));
    CHECK(!apple_kbd_report(&l, r1, 9, boot, &fn));

    CHECK(apple_kbd_layout(kbd_noid, sizeof(kbd_noid), &l));
    const uint8_t r3[8] = { 0x10, 0x01, 0x3b, 0, 0, 0, 0, 0 };          /* right ctrl, Fn, F2 */
    CHECK(apple_kbd_report(&l, r3, sizeof(r3), boot, &fn) && boot[0] == 0x10 && boot[2] == 0x3b && fn);
}

static void fn_keys(void)
{
    SECTION("Fn");
    struct apple_fn s;
    memset(&s, 0, sizeof(s));
    CHECK(apple_fn_key(&s, 0x3a, 59, true) == 224);         /* F1: brightness down */
    CHECK(apple_fn_key(&s, 0x3b, 60, true) == 225);
    CHECK(apple_fn_key(&s, 0x43, 68, true) == 113);         /* F10: mute */
    CHECK(apple_fn_key(&s, 0x44, 87, true) == 114);
    CHECK(apple_fn_key(&s, 0x45, 88, true) == 115);
    CHECK(apple_fn_key(&s, 0x40, 65, true) == 165);         /* F7: previous */
    CHECK(apple_fn_key(&s, 0x3c, 61, true) == 61);          /* F3 stays */
    CHECK(apple_fn_key(&s, 0x04, 30, true) == 30);
    CHECK(apple_fn_key(&s, 0x2a, 14, true) == 14);          /* backspace without Fn */
    s.fn = true;                                            /* Fn goes down while F1 is held */
    CHECK(apple_fn_key(&s, 0x3a, 59, false) == 224);        /* released as pressed */
    CHECK(apple_fn_key(&s, 0x3a, 59, true) == 59);          /* Fn+F1: F1 */
    CHECK(apple_fn_key(&s, 0x45, 88, true) == 88);
    CHECK(apple_fn_key(&s, 0x2a, 14, true) == 111);         /* Fn+backspace: delete */
    CHECK(apple_fn_key(&s, 0x52, 103, true) == 104);        /* Fn+up: page up */
    CHECK(apple_fn_key(&s, 0x50, 105, true) == 102);        /* Fn+left: home */
    s.fn = false;
    CHECK(apple_fn_key(&s, 0x3a, 59, false) == 59);
    CHECK(apple_fn_key(&s, 0x2a, 14, false) == 111);
    CHECK(apple_fn_key(&s, 0x52, 103, false) == 104);
    CHECK(apple_fn_key(&s, 0x3b, 60, false) == 225);        /* pressed before Fn */
    CHECK(apple_fn_key(&s, 0x3b, 60, true) == 225);
    CHECK(!(s.other[0x3a / 8] & 1 << 0x3a % 8) && !(s.other[0x2a / 8] & 1 << 0x2a % 8) && !(s.other[0x52 / 8] & 1 << 0x52 % 8));
    CHECK(s.other[0x45 / 8] & 1 << 0x45 % 8);               /* F12 still held as volume up */
}

/* Linux's struct tp_finger, 14 little-endian 16-bit fields */
struct tp_finger {
    uint16_t origin, abs_x, abs_y, rel_x, rel_y, tool_major, tool_minor, orientation, touch_major, touch_minor,
             unused[2], pressure, multi;
};

static unsigned packet(uint8_t *p, const int (*xy)[2], int n, bool button)
{
    memset(p, 0, BCM5974_REPORT);
    p[31] = button;
    for (int k = 0; k < n; k++) {
        struct tp_finger f = { 0 };
        f.abs_x = (uint16_t)xy[k][0];
        f.abs_y = (uint16_t)xy[k][1];
        f.touch_major = xy[k][0] == 9999 ? 0 : 800;         /* 9999: a finger that has left */
        f.pressure = 30;
        const uint16_t *w = (const uint16_t *)&f;
        for (unsigned j = 0; j < sizeof(f) / 2; j++) {
            p[46 + 2 + k * 30 + 2 * j] = (uint8_t)w[j];
            p[46 + 2 + k * 30 + 2 * j + 1] = (uint8_t)(w[j] >> 8);
        }
    }
    return 46 + 30u * (unsigned)n;
}

static void fingers(void)
{
    SECTION("finger reports");
    _Static_assert(sizeof(struct tp_finger) == 28, "tp_finger");
    static uint8_t p[BCM5974_REPORT];
    struct bcm5974_finger f[2];
    bool pressed;
    int one[1][2] = { { 1000, 2000 } };
    unsigned n = packet(p, one, 1, false);
    CHECK(n == 76 && bcm5974_fingers(p, n, f, 2, &pressed) == 1 && !pressed);
    CHECK(f[0].x == 1000 && f[0].y == 6600 - 2000);
    int neg[1][2] = { { -4000, 100 } };
    n = packet(p, neg, 1, true);
    CHECK(bcm5974_fingers(p, n, f, 2, &pressed) == 1 && pressed && f[0].x == -4000 && f[0].y == 6500);
    int three[3][2] = { { 100, 200 }, { 9999, 0 }, { 300, 400 } };
    n = packet(p, three, 3, false);
    CHECK(bcm5974_fingers(p, n, f, 2, &pressed) == 2 && f[1].x == 300 && f[1].y == 6200);
    int many[16][2];
    for (int k = 0; k < 16; k++) { many[k][0] = k; many[k][1] = 0; }
    n = packet(p, many, 16, false);
    CHECK(n == BCM5974_REPORT && bcm5974_fingers(p, n, f, 2, &pressed) == 16 && f[1].x == 1);
    CHECK(bcm5974_fingers(p, 46, f, 2, &pressed) == 0);
    CHECK(bcm5974_fingers(p, 2, f, 2, &pressed) < 0);       /* the answer to the mode switch */
    CHECK(bcm5974_fingers(p, 60, f, 2, &pressed) < 0);
}

static void pad(void)
{
    SECTION("pointer");
    struct bcm5974_pad s;
    struct bcm5974_move m;
    memset(&s, 0, sizeof(s));
    struct bcm5974_finger a[2] = { { 0, 0 }, { 0, 0 } };
    bcm5974_step(&s, a, 1, false, 0, &m);                   /* touch: nothing yet */
    CHECK(!m.dx && !m.dy && !m.wheel && !m.buttons && !m.tap);
    a[0] = (struct bcm5974_finger){ 52, -23 };
    bcm5974_step(&s, a, 1, false, 10, &m);
    CHECK(m.dx == 10 && m.dy == -4 && !m.wheel);
    a[0] = (struct bcm5974_finger){ 55, -25 };              /* the rest carries over */
    bcm5974_step(&s, a, 1, false, 20, &m);
    CHECK(m.dx == 1 && m.dy == -1);
    bcm5974_step(&s, a, 0, false, 300, &m);                 /* long and moved: no tap */
    CHECK(!m.tap);

    SECTION("tap");
    a[0] = (struct bcm5974_finger){ 500, 500 };
    bcm5974_step(&s, a, 1, false, 1000, &m);
    a[0].x += 20;
    bcm5974_step(&s, a, 1, false, 1050, &m);
    bcm5974_step(&s, a, 0, false, 1100, &m);
    CHECK(m.tap && !m.buttons);
    bcm5974_step(&s, a, 1, false, 2000, &m);
    bcm5974_step(&s, a, 0, false, 2500, &m);                /* too long */
    CHECK(!m.tap);

    SECTION("click");
    bcm5974_step(&s, a, 1, false, 3000, &m);
    bcm5974_step(&s, a, 1, true, 3050, &m);
    CHECK(m.buttons == 1);
    a[0].x += 50;                                           /* drag */
    bcm5974_step(&s, a, 1, true, 3100, &m);
    CHECK(m.buttons == 1 && m.dx == 10);
    bcm5974_step(&s, a, 1, false, 3150, &m);
    CHECK(m.buttons == 0);
    bcm5974_step(&s, a, 0, false, 3160, &m);
    CHECK(!m.tap);                                          /* it clicked: no tap */

    SECTION("two fingers");
    struct bcm5974_finger b[2] = { { 0, 3000 }, { 800, 3000 } };
    bcm5974_step(&s, b, 2, false, 4000, &m);
    b[0].y -= 250; b[1].y -= 250;                           /* away from the user */
    bcm5974_step(&s, b, 2, false, 4010, &m);
    CHECK(m.wheel == 2 && !m.dx && !m.dy);
    b[0].y += 130; b[1].y += 130;
    bcm5974_step(&s, b, 2, false, 4020, &m);
    CHECK(m.wheel == -1);
    bcm5974_step(&s, b, 2, true, 4030, &m);                 /* click with two: right */
    CHECK(m.buttons == 2);
    bcm5974_step(&s, b, 2, false, 4040, &m);
    bcm5974_step(&s, b, 0, false, 4050, &m);
    CHECK(!m.tap && !m.buttons);

    SECTION("thumb clicks, finger drags");
    struct bcm5974_finger t[2] = { { 0, 6000 }, { 0, 0 } };
    bcm5974_step(&s, t, 1, false, 5000, &m);
    bcm5974_step(&s, t, 1, true, 5010, &m);
    CHECK(m.buttons == 1);
    t[1] = (struct bcm5974_finger){ 1000, 2000 };
    bcm5974_step(&s, t, 2, true, 5020, &m);                 /* a second finger comes */
    CHECK(m.buttons == 1 && !m.dx);
    t[1].x += 100; t[0].x += 5;
    bcm5974_step(&s, t, 2, true, 5030, &m);
    CHECK(m.buttons == 1 && m.dx == 20 && !m.wheel);
}

int main(void)
{
    layout();
    fn_keys();
    fingers();
    pad();
    CHECK(apple_wellspring9(0x05ac, 0x0273) && apple_wellspring9(0x05ac, 0x0272) && !apple_wellspring9(0x05ac, 0x0262));
    CHECK(!apple_wellspring9(0x046d, 0x0273));
    return test_end("usb_hid_apple_test");
}
