/* Host test for the window event queue policy (gui/evqueue.c). Run by tools/test-input.sh. */
#include <stdio.h>
#include "evqueue.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

static struct evq q;
static struct win_event move(int x, int y) { return (struct win_event){ .type = WIN_EV_MOUSE_MOVE, .x = x, .y = y }; }
static struct win_event chr(uint32_t c) { return (struct win_event){ .type = WIN_EV_CHAR, .ch = c }; }
static struct win_event key(uint32_t k, int down) { return (struct win_event){ .type = WIN_EV_KEY, .key = k, .down = (uint8_t)down }; }
static struct win_event btn(int type, int x, int y) { return (struct win_event){ .type = (uint8_t)type, .button = 1, .x = x, .y = y }; }
static void reset(void) { q = (struct evq){ 0 }; }
static int push(struct win_event e) { return evq_push(&q, &e); }

int main(void)
{
    struct win_event e;

    /* moves merge, keys never do */
    reset();
    CHECK(push(move(1, 1)) == EVQ_ADDED && push(move(2, 2)) == EVQ_MERGED && push(move(3, 4)) == EVQ_MERGED);
    CHECK(evq_count(&q) == 1 && q.merged == 2);
    CHECK(push(chr('a')) == EVQ_ADDED && push(chr('a')) == EVQ_ADDED && push(key(WK_ENTER, 1)) == EVQ_ADDED && push(key(WK_ENTER, 1)) == EVQ_ADDED);
    CHECK(push(move(9, 9)) == EVQ_ADDED);                           /* a key lies between: a new move, order kept */
    CHECK(evq_pop(&q, &e) && e.type == WIN_EV_MOUSE_MOVE && e.x == 3 && e.y == 4);
    CHECK(evq_pop(&q, &e) && e.ch == 'a' && evq_pop(&q, &e) && e.ch == 'a');
    CHECK(evq_pop(&q, &e) && e.key == WK_ENTER && evq_pop(&q, &e) && e.key == WK_ENTER);
    CHECK(evq_pop(&q, &e) && e.x == 9 && !evq_pop(&q, &e));

    /* a merged move has the newest move's time */
    struct win_event t1 = move(1, 1), t2 = move(2, 2);
    t1.time_us = 10; t2.time_us = 20;
    CHECK(push(t1) == EVQ_ADDED && push(t2) == EVQ_MERGED && evq_pop(&q, &e) && e.time_us == 20);

    /* events that differ in anything but the coordinates stay apart: mods (any bit), button */
    reset();
    struct win_event m = move(1, 1), flagged = move(2, 2), shifted = move(3, 3);
    flagged.mods = 0x80; shifted.mods = WIN_MOD_SHIFT;
    CHECK(push(m) == EVQ_ADDED && push(flagged) == EVQ_ADDED && push(shifted) == EVQ_ADDED && push(m) == EVQ_ADDED);
    flagged.x = 7;
    CHECK(push(m) == EVQ_MERGED && push(flagged) == EVQ_ADDED && push(flagged) == EVQ_MERGED && evq_count(&q) == 5);
    for (int i = 0; i < 4; i++) evq_pop(&q, &e);
    CHECK(evq_pop(&q, &e) && e.mods == 0x80 && e.x == 7);           /* the merged event keeps its mods byte */

    /* scroll steps add up */
    reset();
    struct win_event s = { .type = WIN_EV_SCROLL, .y = 1 };
    CHECK(push(s) == EVQ_ADDED && push(s) == EVQ_MERGED);
    s.y = -3;
    CHECK(push(s) == EVQ_MERGED && evq_pop(&q, &e) && e.y == -1);

    /* the moves of a locked pointer add up; a move of the pointer between them starts a new sum */
    reset();
    struct win_event r = { .type = WIN_EV_RAW_MOTION, .x = 3, .y = -2 };
    CHECK(push(r) == EVQ_ADDED && push(r) == EVQ_MERGED && push(move(1, 1)) == EVQ_ADDED && push(r) == EVQ_ADDED);
    CHECK(evq_pop(&q, &e) && e.type == WIN_EV_RAW_MOTION && e.x == 6 && e.y == -4);

    /* theme changes: one waits at most, brought up to date where it is; nothing else moves */
    reset();
    struct win_event th = { .type = WIN_EV_THEME, .down = 1, .key = 0x112233 };
    CHECK(push(chr('a')) == EVQ_ADDED && push(th) == EVQ_ADDED && push(chr('b')) == EVQ_ADDED);
    th.down = 0;
    th.key = 0x445566;
    CHECK(evq_waiting(&q, WIN_EV_THEME) && !evq_waiting(&q, WIN_EV_CLOSE));
    CHECK(push(th) == EVQ_MERGED && evq_count(&q) == 3);
    CHECK(evq_pop(&q, &e) && e.ch == 'a');
    CHECK(evq_pop(&q, &e) && e.type == WIN_EV_THEME && e.down == 0 && e.key == 0x445566);
    CHECK(evq_pop(&q, &e) && e.ch == 'b' && evq_empty(&q));

    /* a flood of moves with keys and buttons in between: everything but moves arrives, in order */
    reset();
    int sent = 0;
    for (int i = 0; i < 2000; i++) {
        push(move(i, i + 1));
        push(move(i + 1, i + 2));
        if (i % 20 == 0 && sent < 90) { CHECK(push(chr('A' + sent % 26)) == EVQ_ADDED); sent++; }
        if (i % 20 == 10 && sent < 90) { CHECK(push(btn(WIN_EV_MOUSE_DOWN, i, i)) == EVQ_ADDED); CHECK(push(btn(WIN_EV_MOUSE_UP, i, i)) == EVQ_ADDED); sent += 2; }
    }
    CHECK(q.lost == 0 && q.evicted_moves == 0 && evq_count(&q) <= EVQ_SIZE);
    int got = 0, last_x = -1, last_y = -1, order_ok = 1, downs = 0, ups = 0, chars = 0;
    while (evq_pop(&q, &e)) {
        if (e.type == WIN_EV_MOUSE_MOVE) { last_x = e.x; last_y = e.y; continue; }
        if (e.type == WIN_EV_CHAR) { if (e.ch != (uint32_t)('A' + got % 26)) order_ok = 0; got++; chars++; }
        if (e.type == WIN_EV_MOUSE_DOWN) { got++; downs++; }
        if (e.type == WIN_EV_MOUSE_UP) { if (ups >= downs) order_ok = 0; got += 1; ups++; }
    }
    CHECK(got == sent && order_ok && downs == ups && chars == 30);
    CHECK(last_x == 2000 && last_y == 2001);                        /* the app ends on the latest pointer position */

    /* moves cannot take the reserved room; their position still reaches the newest waiting move */
    reset();
    int pairs = (EVQ_SIZE - EVQ_RESERVE) / 2, total = pairs + EVQ_RESERVE;      /* 96 move/char pairs, then room for characters only */
    for (int i = 0; i < total; i++) { push(move(i, i)); CHECK(push(chr('x')) == EVQ_ADDED); }
    CHECK(evq_count(&q) == EVQ_SIZE && q.lost == 0 && q.evicted_moves == 0);
    CHECK(q.dropped_moves == 0 && q.merged == (uint32_t)EVQ_RESERVE);
    int nch = 0, nmv = 0, lastm = -1;
    while (evq_pop(&q, &e)) { if (e.type == WIN_EV_CHAR) nch++; else { nmv++; lastm = e.x; } }
    CHECK(nch == total && nmv == pairs && lastm == total - 1);

    /* full of keys with moves among them: a move gives up its place, releases included arrive */
    reset();
    for (int i = 0; i < EVQ_SIZE - EVQ_RESERVE; i++) { if (i % 2) push(key('k', 1)); else push(move(i, i)); }
    for (int i = 0; i < EVQ_RESERVE; i++) CHECK(push(key('r', 0)) == EVQ_ADDED);
    CHECK(evq_count(&q) == EVQ_SIZE);
    CHECK(push(key('z', 0)) == EVQ_EVICTED_MOVE && evq_count(&q) == EVQ_SIZE && q.evicted_moves == 1 && q.lost == 0);
    CHECK(evq_pop(&q, &e) && e.type == WIN_EV_KEY && e.key == 'k');  /* the oldest move is gone, the key after it is first */
    int nrel = 0; uint32_t lastkey = 0;
    while (evq_pop(&q, &e)) if (e.type == WIN_EV_KEY) { lastkey = e.key; if (!e.down) nrel++; }
    CHECK(nrel == EVQ_RESERVE + 1 && lastkey == 'z');

    /* total exhaustion: only keys waiting. The new event is lost and counted; nothing waiting is harmed */
    reset();
    for (int i = 0; i < EVQ_SIZE; i++) CHECK(push(chr((uint32_t)i)) == EVQ_ADDED);
    CHECK(push(key('q', 0)) == EVQ_LOST && q.lost == 1 && push(move(1, 1)) == EVQ_DROPPED_MOVE && q.dropped_moves == 1);
    int seq = 1;
    for (int i = 0; i < EVQ_SIZE; i++) if (!evq_pop(&q, &e) || e.ch != (uint32_t)i) seq = 0;
    CHECK(seq && evq_empty(&q) && q.max_depth == EVQ_SIZE);

    /* a slot that was read is cleared: typed characters do not stay behind in the queue */
    reset();
    for (int i = 0; i < 10; i++) push(chr('p' + (uint32_t)i));
    while (evq_pop(&q, &e)) { }
    int clean = 1;
    for (unsigned i = 0; i < sizeof(q.q); i++) if (((const unsigned char *)q.q)[i]) clean = 0;
    CHECK(clean);

    /* closing a window: everything still waiting is wiped, the queue is empty and usable again */
    reset();
    for (int i = 0; i < 100; i++) { push(chr('s' + (uint32_t)(i % 5))); push(move(i, i)); push(key(WK_ENTER, 1)); }
    CHECK(evq_count(&q) > 100);
    uint32_t merged_before = q.merged;
    evq_wipe(&q);
    clean = 1;
    for (unsigned i = 0; i < sizeof(q.q); i++) if (((const unsigned char *)q.q)[i]) clean = 0;
    CHECK(clean && evq_empty(&q) && !evq_pop(&q, &e) && q.merged == merged_before);
    CHECK(push(chr('n')) == EVQ_ADDED && evq_pop(&q, &e) && e.ch == 'n');

    /* indices wrap around */
    reset();
    q.head = q.tail = 0xFFFFFFF0u;
    for (int i = 0; i < 40; i++) { push(chr((uint32_t)i)); push(move(i, i)); }
    seq = 1;
    for (int i = 0; i < 40; i++) { if (!evq_pop(&q, &e) || e.ch != (uint32_t)i) seq = 0; if (!evq_pop(&q, &e) || e.x != i) seq = 0; }
    CHECK(seq && evq_empty(&q));

    printf("evqueue: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
