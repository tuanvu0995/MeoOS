/* Host test for the Mouse settings logic (gui/pointer.c). Run by tools/test-input.sh. */
#include <stdint.h>
#include <stdio.h>
#include "pointer.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void)
{
    struct ptr_config c;
    struct ptr_state s = { 0 };
    ptr_config_default(&c);
    CHECK(c.speed == 100 && c.scroll_speed == 100 && c.double_ms == 450 && !c.natural && !c.swap && c.accel);
    c.accel = false;                                        /* acceleration: tests/host/pointer_accel_test.c */

    /* ---- defaults change nothing ---- */
    int sum = 0;
    for (int i = -20; i <= 20; i++) { CHECK(ptr_motion(&s, &c, 0, i, false) == i); CHECK(ptr_scroll(&s, &c, i, false) == i); sum += i; }
    CHECK(s.rem[0] == 0 && s.scroll_rem == 0 && sum == 0);

    /* ---- pointer speed: remainders are kept, slow movement is not lost ---- */
    s = (struct ptr_state){ 0 };
    c.speed = 25;
    int moved = 0, zero_calls = 0;
    for (int i = 0; i < 400; i++) { int p = ptr_motion(&s, &c, 0, 1, false); moved += p; if (!p) zero_calls++; }
    CHECK(moved == 100 && zero_calls == 300);               /* 400 counts at 25 % = 100 pixels, one every fourth count */
    moved = 0;
    for (int i = 0; i < 400; i++) moved += ptr_motion(&s, &c, 0, -1, false);
    CHECK(moved == -100 && s.rem[0] == 0);                  /* the same back: the pointer returns to where it was */
    c.speed = 150;
    moved = 0;
    for (int i = 0; i < 7; i++) moved += ptr_motion(&s, &c, 1, 1, false);
    CHECK(moved == 10 && s.rem[1] == PTR_UNIT / 2);         /* 10.5 pixels: 10 now, half a pixel kept */
    CHECK(ptr_motion(&s, &c, 1, 1, false) == 2 && s.rem[1] == 0);
    CHECK(s.rem[0] == 0);                                   /* the axes do not share a remainder */
    c.speed = 400;
    CHECK(ptr_motion(&s, &c, 0, 3, false) == 12 && ptr_motion(&s, &c, 0, -3, false) == -12);
    c.speed = 33;                                           /* reversing direction uses up the fraction, nothing is invented */
    s = (struct ptr_state){ 0 };
    moved = 0;
    for (int i = 0; i < 100; i++) moved += ptr_motion(&s, &c, 0, i % 2 ? -1 : 1, false);
    CHECK(moved == 0);

    /* ---- scroll speed and natural scrolling ---- */
    s = (struct ptr_state){ 0 };
    c.scroll_speed = 50;
    CHECK(ptr_scroll(&s, &c, 1, false) == 0 && ptr_scroll(&s, &c, 1, false) == 1);         /* every second notch */
    CHECK(ptr_scroll(&s, &c, -1, false) == 0 && ptr_scroll(&s, &c, -1, false) == -1);
    c.scroll_speed = 250;
    CHECK(ptr_scroll(&s, &c, 1, false) == 2 && ptr_scroll(&s, &c, 1, false) == 3);         /* 2.5 per notch: 2, then 3 */
    c.scroll_speed = 100;
    c.natural = true;
    CHECK(ptr_scroll(&s, &c, 1, false) == -1 && ptr_scroll(&s, &c, -3, false) == 3);       /* reversed */
    c.scroll_speed = 25;
    int lines = 0;
    for (int i = 0; i < 8; i++) lines += ptr_scroll(&s, &c, 1, false);
    CHECK(lines == -2);                                                      /* reversed and scaled, fraction kept */
    c.natural = false;

    /* ---- button swap ---- */
    s = (struct ptr_state){ 0 };
    CHECK(ptr_button(&s, &c, 1, true, false) == 1 && ptr_button(&s, &c, 1, false, false) == 1);
    CHECK(ptr_button(&s, &c, 2, true, false) == 2 && ptr_button(&s, &c, 2, false, false) == 2);
    c.swap = true;
    CHECK(ptr_button(&s, &c, 1, true, false) == 2 && ptr_button(&s, &c, 1, false, false) == 2);
    CHECK(ptr_button(&s, &c, 2, true, false) == 1 && ptr_button(&s, &c, 2, false, false) == 1);
    /* the setting changes while a button is held: its release matches its press */
    c.swap = false;
    CHECK(ptr_button(&s, &c, 1, true, false) == 1);
    c.swap = true;
    CHECK(ptr_button(&s, &c, 1, false, false) == 1);                                /* not 2: nothing is left stuck */
    CHECK(ptr_button(&s, &c, 1, true, false) == 2 && ptr_button(&s, &c, 1, false, false) == 2);
    /* ... also with the other button pressed in between: two held buttons are never reported as the same one */
    c.swap = false;
    CHECK(ptr_button(&s, &c, 1, true, false) == 1);
    c.swap = true;
    CHECK(ptr_button(&s, &c, 2, true, false) == 2);                                 /* would be 1, which is still held */
    CHECK(ptr_button(&s, &c, 1, false, false) == 1 && ptr_button(&s, &c, 2, false, false) == 2);
    CHECK(s.sent_as[1] == 0 && s.sent_as[2] == 0);
    /* stray events: a release without a press, a second press, an unknown button */
    CHECK(ptr_button(&s, &c, 1, false, false) == 0);
    CHECK(ptr_button(&s, &c, 1, true, false) == 2 && ptr_button(&s, &c, 1, true, false) == 0 && ptr_button(&s, &c, 1, false, false) == 2);
    CHECK(ptr_button(&s, &c, 3, true, false) == 0 && ptr_button(&s, &c, 0, true, false) == 0 && ptr_button(&s, &c, -1, false, false) == 0);
    c.swap = false;

    /* ---- double click ---- */
    s = (struct ptr_state){ 0 };
    CHECK(ptr_click_count(&s, &c, 1, 7, 100, 100, 1000, false) == 1);
    CHECK(ptr_click_count(&s, &c, 1, 7, 100, 100, 1449, false) == 2);               /* 449 ms later: double */
    CHECK(ptr_click_count(&s, &c, 1, 7, 100, 100, 1500, false) == 1);               /* a third quick press starts over */
    CHECK(ptr_click_count(&s, &c, 1, 7, 100, 100, 1950, false) == 1);               /* exactly 450 ms: too late */
    CHECK(ptr_click_count(&s, &c, 1, 7, 105, 95, 2000, false) == 2);                /* 5 pixels away still counts */
    CHECK(ptr_click_count(&s, &c, 1, 7, 100, 100, 3000, false) == 1);
    CHECK(ptr_click_count(&s, &c, 1, 7, 106, 100, 3100, false) == 1);               /* 6 pixels away: a new click */
    CHECK(ptr_click_count(&s, &c, 2, 7, 106, 100, 3200, false) == 1);               /* another button */
    CHECK(ptr_click_count(&s, &c, 2, 8, 106, 100, 3300, false) == 1);               /* another window */
    CHECK(ptr_click_count(&s, &c, 2, 8, 106, 100, 3400, false) == 2);
    c.double_ms = 200;
    CHECK(ptr_click_count(&s, &c, 1, 1, 0, 0, 5000, false) == 1 && ptr_click_count(&s, &c, 1, 1, 0, 0, 5200, false) == 1);
    CHECK(ptr_click_count(&s, &c, 1, 1, 0, 0, 5399, false) == 2);
    c.double_ms = 900;
    CHECK(ptr_click_count(&s, &c, 1, 1, 0, 0, 0xFFFFFF00u, false) == 1);
    CHECK(ptr_click_count(&s, &c, 1, 1, 0, 0, 0x00000283u, false) == 2);            /* 899 ms later, across a wrap of the clock */
    CHECK(ptr_click_count(&s, &c, 1, 1, 0, 0, 10000, false) == 1 && ptr_click_count(&s, &c, 1, 1, 0, 0, 10900, false) == 1);

    /* ---- the edge of the screen: clamped, and no hidden travel to undo ---- */
    ptr_config_default(&c);
    c.speed = 50;
    s = (struct ptr_state){ 0 };
    int x = 795;
    for (int i = 0; i < 21; i++) x = ptr_move(&s, &c, 0, x, 1, 800, false);
    CHECK(x == 799 && s.rem[0] == 0);                                        /* 10.5 pixels wanted, 4 possible */
    x = ptr_move(&s, &c, 0, x, 50, 800, false);
    CHECK(x == 799 && s.rem[0] == 0);
    x = ptr_move(&s, &c, 0, x, -2, 800, false);
    CHECK(x == 798);                                                         /* turns round at once */
    x = 3;
    x = ptr_move(&s, &c, 0, x, -100, 800, false);
    CHECK(x == 0 && s.rem[0] == 0 && ptr_move(&s, &c, 0, x, 2, 800, false) == 1);
    int y = 300;
    y = ptr_move(&s, &c, 1, y, 3, 600, false);
    CHECK(y == 301 && s.rem[1] == PTR_UNIT / 2);                             /* away from the edge the fraction is kept */
    CHECK(ptr_move(&s, &c, 1, 599, 400, 600, false) == 599 && ptr_move(&s, &c, 0, 5, 1, 0, false) == 0);

    /* ---- absolute positions: the value is signed and stays on the screen ---- */
    CHECK(ptr_abs(0, 800) == 0 && ptr_abs(16384, 800) == 400 && ptr_abs(32767, 800) == 799);
    CHECK(ptr_abs((uint32_t)-1, 800) == 0 && ptr_abs((uint32_t)-4000, 800) == 0);      /* left of the window */
    CHECK(ptr_abs(32768, 800) == 799 && ptr_abs(40000, 800) == 799 && ptr_abs(INT32_MAX, 800) == 799);
    CHECK(ptr_abs(INT32_MIN, 800) == 0 && ptr_abs(32767, 1280) == 1279);

    /* ---- injected events: no speed, no scroll settings, no swap; own click count ---- */
    c = (struct ptr_config){ .speed = 400, .scroll_speed = 25, .double_ms = 450, .natural = true, .swap = true };
    s = (struct ptr_state){ 0 };
    CHECK(ptr_motion(&s, &c, 0, 7, true) == 7 && ptr_motion(&s, &c, 1, -3, true) == -3 && s.rem[0] == 0);
    CHECK(ptr_move(&s, &c, 0, 100, 7, 800, true) == 107 && ptr_move(&s, &c, 0, 795, 50, 800, true) == 799);
    CHECK(ptr_scroll(&s, &c, 1, true) == 1 && ptr_scroll(&s, &c, -2, true) == -2 && s.scroll_rem == 0);
    CHECK(ptr_button(&s, &c, 1, true, true) == 1 && ptr_button(&s, &c, 1, false, true) == 1);
    CHECK(ptr_button(&s, &c, 2, true, true) == 2 && ptr_button(&s, &c, 2, false, true) == 2);
    CHECK(ptr_button(&s, &c, 1, true, false) == 2);                          /* a device button is held (reported as 2) ... */
    CHECK(ptr_button(&s, &c, 1, true, true) == 1 && ptr_button(&s, &c, 1, false, true) == 1);     /* ... an injected click passes by */
    CHECK(ptr_button(&s, &c, 1, false, false) == 2 && s.sent_as[1] == 0);   /* and the device's release still matches its press */
    s = (struct ptr_state){ 0 };
    CHECK(ptr_click_count(&s, &c, 1, 7, 10, 10, 1000, false) == 1);
    CHECK(ptr_click_count(&s, &c, 1, 7, 10, 10, 1100, true) == 1);           /* real then injected: not a double click */
    CHECK(ptr_click_count(&s, &c, 1, 7, 10, 10, 1200, false) == 1);          /* injected then real: neither */
    CHECK(ptr_click_count(&s, &c, 1, 7, 10, 10, 1300, false) == 2);          /* two real ones are */
    CHECK(ptr_click_count(&s, &c, 1, 7, 10, 10, 2000, true) == 1);
    CHECK(ptr_click_count(&s, &c, 1, 7, 10, 10, 2100, true) == 2);           /* two injected ones are, too */
    ptr_config_default(&c);

    /* ---- out-of-range values ---- */
    struct ptr_config bad = { .speed = 0, .scroll_speed = -5, .double_ms = 0, .natural = true, .swap = true };
    ptr_config_clamp(&bad);
    CHECK(bad.speed == 10 && bad.scroll_speed == 25 && bad.double_ms == 200 && bad.natural && bad.swap);
    bad = (struct ptr_config){ .speed = 100000, .scroll_speed = 401, .double_ms = 1 << 30 };
    ptr_config_clamp(&bad);
    CHECK(bad.speed == 400 && bad.scroll_speed == 400 && bad.double_ms == 900);
    /* even an unclamped configuration cannot stop the pointer or make it jump without bound */
    struct ptr_config raw = { .speed = 0, .scroll_speed = -100, .double_ms = -1 };
    s = (struct ptr_state){ 0 };
    moved = 0;
    for (int i = 0; i < 40; i++) moved += ptr_motion(&s, &raw, 0, 1, false);
    CHECK(moved == 4);                                                       /* treated as the slowest speed, not as "never moves" */
    raw.speed = 2000000000;
    CHECK(ptr_motion(&s, &raw, 0, 2000000000, false) == 400000);                    /* no overflow: bounded */
    CHECK(ptr_scroll(&s, &raw, 4, false) == 1);
    CHECK(ptr_click_count(&s, &raw, 1, 1, 0, 0, 100, false) == 1 && ptr_click_count(&s, &raw, 1, 1, 0, 0, 299, false) == 2);

    printf("pointer: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
