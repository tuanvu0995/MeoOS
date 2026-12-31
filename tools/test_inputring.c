/* Host test for the input driver ring (drivers/inputring.c). Run by tools/test-input.sh. */
#include <stdio.h>
#include "inputring.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

enum { SYN = 0, KEY = 1, REL = 2, ABS = 3, KBD = 1, PTR = 2, BTN_LEFT = 0x110 };
static struct inring r;
static uint64_t now_us;                 /* the time each event is put with: one more each */
static void put(int kind, int type, int code, uint32_t value)
{
    struct vinput_event e = { .type = (uint16_t)type, .code = (uint16_t)code, .value = value, .kind = (uint8_t)kind,
                              .us = ++now_us };
    inring_put(&r, &e);
}
static void move(uint32_t x, uint32_t y) { put(PTR, ABS, 0, x); put(PTR, ABS, 1, y); put(PTR, SYN, 0, 0); }
static void key(int code) { put(KBD, KEY, code, 1); put(KBD, SYN, 0, 0); put(KBD, KEY, code, 0); put(KBD, SYN, 0, 0); }

/* What the display server does with the stream: track the position (applied at SYN), collect keys and clicks */
static struct { uint32_t x, y, ax, ay; int nkeys, order_ok, down, clicks; uint32_t click_x[64]; int next_code; } seen;
static void drain(void)
{
    struct vinput_event e;
    while (inring_get(&r, &e)) {
        if (e.type == ABS && e.code == 0) seen.ax = e.value;
        else if (e.type == ABS && e.code == 1) seen.ay = e.value;
        else if (e.type == SYN) { seen.x = seen.ax; seen.y = seen.ay; }
        else if (e.type == KEY && e.code == BTN_LEFT) {
            if (e.value == (uint32_t)seen.down) seen.order_ok = 0;
            seen.down = (int)e.value;
            if (e.value && seen.clicks < 64) seen.click_x[seen.clicks++] = seen.x;
        } else if (e.type == KEY) {
            if (e.value == 1) { if (e.code != seen.next_code) seen.order_ok = 0; seen.nkeys++; }
            else { if (e.code != seen.next_code) seen.order_ok = 0; seen.next_code++; }
        }
    }
}

int main(void)
{
    struct vinput_event e;

    /* moves take no room and the reader gets the latest position, once */
    for (uint32_t i = 1; i <= 10000; i++) move(i, i + 5);
    CHECK(r.head == r.tail && r.merged_moves == 2 * 9999);
    CHECK(inring_get(&r, &e) && e.type == ABS && e.code == 0 && e.value == 10000 && e.kind == PTR);
    CHECK(inring_get(&r, &e) && e.type == ABS && e.code == 1 && e.value == 10005);
    CHECK(inring_get(&r, &e) && e.type == SYN && !inring_get(&r, &e));

    /* a flood of moves with typing and clicks in it: every key and button arrives, in order, and each
     * click lands where the pointer was when the button went down */
    r = (struct inring){ 0 };
    seen.order_ok = 1; seen.next_code = 2;
    int code = 2, clicks = 0;
    for (uint32_t i = 1; i <= 6000; i++) {
        move(i, 2 * i);
        if (i % 100 == 0) key(code++);                                  /* 60 keys = 120 events ... */
        if (i % 500 == 250) { put(PTR, KEY, BTN_LEFT, 1); put(PTR, SYN, 0, 0); clicks++; }
        if (i % 500 == 260) { put(PTR, KEY, BTN_LEFT, 0); put(PTR, SYN, 0, 0); }
        if (i % 2000 == 0) drain();                                     /* ... read only three times */
    }
    drain();
    CHECK(seen.nkeys == 60 && seen.next_code == 62 && seen.order_ok && seen.clicks == clicks && clicks == 12 && !seen.down);
    int at_ok = 1;
    for (int i = 0; i < clicks; i++) if (seen.click_x[i] != (uint32_t)(250 + 500 * i)) at_ok = 0;
    CHECK(at_ok);
    CHECK(seen.x == 6000 && seen.y == 12000);                           /* latest position */
    CHECK(r.dropped_presses == 0 && r.lost_releases == 0 && r.late_positions == 0);

    /* keys of two devices keep their order: Shift (keyboard) before the click (pointer) */
    r = (struct inring){ 0 };
    put(KBD, KEY, 42, 1); move(7, 7); put(PTR, KEY, BTN_LEFT, 1); put(PTR, KEY, BTN_LEFT, 0); put(KBD, KEY, 42, 0);
    CHECK(inring_get(&r, &e) && e.type == KEY && e.code == 42 && e.value == 1);
    CHECK(inring_get(&r, &e) && e.type == ABS && inring_get(&r, &e) && e.type == ABS && inring_get(&r, &e) && e.type == SYN);
    CHECK(inring_get(&r, &e) && e.code == BTN_LEFT && e.value == 1 && inring_get(&r, &e) && e.code == BTN_LEFT && e.value == 0);
    CHECK(inring_get(&r, &e) && e.code == 42 && e.value == 0 && !inring_get(&r, &e));

    /* times: a key keeps its own, a position written in front of a click has its newest part's */
    r = (struct inring){ 0 };
    now_us = 100;
    put(KBD, KEY, 30, 1); move(1, 1); move(2, 2); put(PTR, KEY, BTN_LEFT, 1);
    CHECK(inring_get(&r, &e) && e.code == 30 && e.us == 101);
    CHECK(inring_get(&r, &e) && e.type == ABS && e.us == 106 && inring_get(&r, &e) && e.us == 106);
    CHECK(inring_get(&r, &e) && e.type == SYN && e.us == 106);
    CHECK(inring_get(&r, &e) && e.code == BTN_LEFT && e.us == 108 && !inring_get(&r, &e));

    /* SYN and device repeats are not stored */
    put(KBD, SYN, 0, 0); put(KBD, KEY, 30, 2);
    CHECK(!inring_get(&r, &e) && r.head == r.tail);

    /* presses stop at the reserve, releases may use it; a release is lost only when the ring is full */
    r = (struct inring){ 0 };
    for (int i = 0; i < INRING_SIZE; i++) put(KBD, KEY, 30, 1);
    CHECK(r.head - r.tail == INRING_SIZE - INRING_RESERVE && r.dropped_presses == INRING_RESERVE);
    for (int i = 0; i < INRING_RESERVE; i++) put(KBD, KEY, 30, 0);
    CHECK(r.head - r.tail == INRING_SIZE && r.lost_releases == 0);
    put(KBD, KEY, 30, 0);
    CHECK(r.lost_releases == 1 && r.max_depth == INRING_SIZE);
    move(5, 6); put(PTR, KEY, BTN_LEFT, 0);                             /* full: position kept as state, release counted */
    CHECK(r.late_positions == 1 && r.lost_releases == 2);
    int n = 0, releases = 0;
    uint32_t px = 0;
    while (inring_get(&r, &e)) { n++; if (e.type == KEY && !e.value) releases++; if (e.type == ABS && e.code == 0) px = e.value; }
    CHECK(n == INRING_SIZE + 3 && releases == INRING_RESERVE && px == 5);

    /* a slot that was read is cleared: key codes do not stay behind in the ring */
    r = (struct inring){ 0 };
    for (int i = 0; i < 10; i++) key(30 + i);
    while (inring_get(&r, &e)) { }
    int clean = 1;
    for (unsigned i = 0; i < sizeof(r.ev); i++) if (((const unsigned char *)r.ev)[i]) clean = 0;
    CHECK(clean);

    /* relative motion (a mouse): the counts add up and take no room; a click lands after the distance
     * moved before it */
    r = (struct inring){ 0 };
    for (int i = 0; i < 5000; i++) { put(PTR, REL, 0, 2); put(PTR, REL, 1, (uint32_t)-1); put(PTR, SYN, 0, 0); }
    CHECK(r.head == r.tail);
    put(PTR, KEY, BTN_LEFT, 1); put(PTR, SYN, 0, 0);
    put(PTR, REL, 0, 3); put(PTR, SYN, 0, 0);
    put(PTR, KEY, BTN_LEFT, 0); put(PTR, SYN, 0, 0);
    put(PTR, REL, 0, (uint32_t)-4); put(PTR, REL, 0, 1);
    CHECK(inring_get(&r, &e) && e.type == REL && e.code == 0 && (int32_t)e.value == 10000 && e.kind == PTR);
    CHECK(inring_get(&r, &e) && e.type == REL && e.code == 1 && (int32_t)e.value == -5000);
    CHECK(inring_get(&r, &e) && e.type == SYN);
    CHECK(inring_get(&r, &e) && e.type == KEY && e.code == BTN_LEFT && e.value == 1);
    CHECK(inring_get(&r, &e) && e.type == REL && e.code == 0 && (int32_t)e.value == 3 && inring_get(&r, &e) && e.type == SYN);
    CHECK(inring_get(&r, &e) && e.type == KEY && e.code == BTN_LEFT && e.value == 0);
    CHECK(inring_get(&r, &e) && e.type == REL && (int32_t)e.value == -3 && inring_get(&r, &e) && e.type == SYN && e.kind == PTR);
    CHECK(!inring_get(&r, &e) && r.rel[0] == 0 && r.rel[1] == 0);
    put(PTR, REL, 8, 1);                                                /* the wheel is an event of its own, not motion */
    CHECK(inring_get(&r, &e) && e.type == REL && e.code == 8 && e.value == 1 && !inring_get(&r, &e));

    /* indices wrap around */
    r = (struct inring){ 0 };
    r.head = r.tail = 0xFFFFFFF8u;
    for (int i = 0; i < 20; i++) put(KBD, KEY, i, 1);
    int seq = 1;
    for (int i = 0; i < 20; i++) if (!inring_get(&r, &e) || e.code != i) seq = 0;
    CHECK(seq && !inring_get(&r, &e));

    printf("inputring: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
