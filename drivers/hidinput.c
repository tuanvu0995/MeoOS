/* See include/hidinput.h. A boot mouse reports relative motion, sent as EV_REL like a virtio mouse. */
#include "kernel.h"
#include "vinput.h"
#include "hidinput.h"

enum { EV_SYN = 0, EV_KEY = 1, EV_REL = 2 };

static unsigned keyboards;      /* atomic */

void hidinput_keyboards_change(int by) { __atomic_add_fetch(&keyboards, (unsigned)by, __ATOMIC_RELEASE); }
unsigned hidinput_keyboards(void) { return __atomic_load_n(&keyboards, __ATOMIC_ACQUIRE); }

static unsigned trackpads, apple_keyboards;     /* atomic */
static bool fn_keys;                            /* atomic */

void hidinput_trackpads_change(int by) { __atomic_add_fetch(&trackpads, (unsigned)by, __ATOMIC_RELEASE); }
unsigned hidinput_trackpads(void) { return __atomic_load_n(&trackpads, __ATOMIC_ACQUIRE); }
void hidinput_apple_keyboards_change(int by) { __atomic_add_fetch(&apple_keyboards, (unsigned)by, __ATOMIC_RELEASE); }
unsigned hidinput_apple_keyboards(void) { return __atomic_load_n(&apple_keyboards, __ATOMIC_ACQUIRE); }
void hidinput_set_fn_keys(bool on) { __atomic_store_n(&fn_keys, on, __ATOMIC_RELAXED); }
bool hidinput_fn_keys(void) { return __atomic_load_n(&fn_keys, __ATOMIC_RELAXED); }

static void push(uint8_t kind, uint16_t type, uint16_t code, uint32_t value)
{
    vinput_put(&(struct vinput_event){ .type = type, .code = code, .value = value, .kind = kind });
}

/* HID keyboard usage (page 7) -> evdev key code, usages 0x04..0x65 */
static const uint8_t usage_key[0x66] = {
    [0x04] = 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,   /* a-z */
    [0x1e] = 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,                                                                           /* 1-0 */
    [0x28] = 28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58,     /* enter esc bksp tab space - = [ ] \ # ; ' ` , . / caps */
    [0x3a] = 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,                            /* F1-F12 */
    [0x46] = 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,             /* sysrq scroll pause ins home pgup del end pgdn right left down up */
    [0x53] = 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83,        /* keypad */
    [0x64] = 86, 127,                                                                   /* 102nd key, menu */
};
static const uint8_t mod_key[8] = { 29, 42, 56, 125, 97, 54, 100, 126 };        /* ctrl shift alt meta, left then right */

static bool has(const uint8_t *r, uint8_t usage)
{
    for (int i = 2; i < 8; i++) if (r[i] == usage) return true;
    return false;
}

void hidinput_keyboard(uint8_t last[8], const uint8_t r[8]) { hidinput_keyboard_map(last, r, NULL, NULL); }

void hidinput_keyboard_map(uint8_t last[8], const uint8_t r[8], hidinput_map_fn map, void *arg)
{
    if (r[2] == 1) return;                      /* too many keys held: the report carries no information */
    for (int b = 0; b < 8; b++)
        if ((r[0] ^ last[0]) & (1 << b)) push(1, EV_KEY, mod_key[b], r[0] >> b & 1);
    for (int i = 2; i < 8; i++) {               /* released, then pressed */
        uint8_t u = last[i];
        if (u >= 4 && u < sizeof(usage_key) && usage_key[u] && !has(r, u))
            push(1, EV_KEY, map ? map(arg, u, usage_key[u], false) : usage_key[u], 0);
    }
    for (int i = 2; i < 8; i++) {
        uint8_t u = r[i];
        if (u >= 4 && u < sizeof(usage_key) && usage_key[u] && !has(last, u))
            push(1, EV_KEY, map ? map(arg, u, usage_key[u], true) : usage_key[u], 1);
    }
    memcpy(last, r, 8);
}

void hidinput_mouse(uint8_t *last, uint8_t buttons, int dx, int dy, int wheel)
{
    static const uint16_t btn[3] = { 0x110, 0x111, 0x112 };     /* left, right, middle */
    for (int b = 0; b < 3; b++)
        if ((buttons ^ *last) & (1 << b)) push(2, EV_KEY, btn[b], buttons >> b & 1);
    *last = buttons;
    if (dx) push(2, EV_REL, 0, (uint32_t)dx);
    if (dy) push(2, EV_REL, 1, (uint32_t)dy);
    if (wheel) push(2, EV_REL, 8, (uint32_t)wheel);
    if (dx || dy) push(2, EV_SYN, 0, 0);
}

void hidinput_trackpad(struct trackpad_touch *last, const struct trackpad_touch *now)
{
    static const uint16_t btn[2] = { 0x110, 0x111 };
    if (now->touch && !last->touch) push(VINPUT_TRACKPAD, EV_KEY, TRACKPAD_CODE_TOUCH, 1);
    if (now->scrolling && !last->scrolling) push(VINPUT_TRACKPAD, EV_KEY, TRACKPAD_CODE_SCROLLING, 1);
    for (int b = 0; b < 2; b++)
        if ((now->buttons ^ last->buttons) & (1 << b)) push(VINPUT_TRACKPAD, EV_KEY, btn[b], now->buttons >> b & 1);
    if (now->dx) push(VINPUT_TRACKPAD, EV_REL, 0, (uint32_t)now->dx);
    if (now->dy) push(VINPUT_TRACKPAD, EV_REL, 1, (uint32_t)now->dy);
    if (now->dx || now->dy) push(VINPUT_TRACKPAD, EV_SYN, 0, 0);
    if (now->scroll) push(VINPUT_TRACKPAD, EV_REL, 8, (uint32_t)now->scroll);
    if (!now->scrolling && last->scrolling) push(VINPUT_TRACKPAD, EV_KEY, TRACKPAD_CODE_SCROLLING, 0);
    if (now->gesture) {
        push(VINPUT_TRACKPAD, EV_KEY, now->gesture, 1);
        push(VINPUT_TRACKPAD, EV_KEY, now->gesture, 0);
    }
    if (!now->touch && last->touch) push(VINPUT_TRACKPAD, EV_KEY, TRACKPAD_CODE_TOUCH, 0);
    *last = *now;
}
