/* Host test for the motion of the pointer (gui/cursor_anim.c). Run by tools/test-input.sh. */
#include <stdio.h>
#include "cursor_anim.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

static struct cursor_look at(struct cursor_anim *a, uint32_t now) { return cursor_anim_look(a, 1, now); }

int main(void)
{
    struct cursor_anim a = { 0 };

    /* ---- at rest nothing changes, whatever the time ---- */
    struct cursor_look rest = at(&a, 0);
    CHECK(rest.size == 100 && !rest.frame && !rest.dx && !rest.large);
    CHECK(cursor_look_equal(rest, at(&a, 1000000)) && cursor_look_equal(rest, at(&a, 0xFFFFFFFF)));

    /* ---- a new shape grows, and only a new one ---- */
    cursor_anim_shape(&a, 0, 100);
    CHECK(!a.growing);
    cursor_anim_shape(&a, 1, 1000);
    CHECK(at(&a, 1000).size == CURSOR_GROW_FROM && at(&a, 1015).size == CURSOR_GROW_FROM);   /* one step per frame */
    CHECK(at(&a, 1064).size > CURSOR_GROW_FROM && at(&a, 1064).size < 100);
    CHECK(at(&a, 1200).size == 100 && !a.growing);
    CHECK(at(&a, 1000).size == 100);            /* forgotten: the clock coming round does not replay it */

    /* ---- a press: down to 82 percent and back ---- */
    cursor_anim_press(&a, 2000);
    CHECK(at(&a, 2000).size == 100);
    CHECK(at(&a, 2080).size == CURSOR_PRESS_TO);
    CHECK(at(&a, 2112).size > CURSOR_PRESS_TO && at(&a, 2112).size < 100);
    CHECK(at(&a, 2160).size == 100 && !a.pressed);

    /* ---- the shake of a refused drop ---- */
    cursor_anim_refuse(&a, 3000);
    int lowest = 0, highest = 0;
    for (uint32_t t = 3000; t < 3000 + CURSOR_REFUSE_MS; t++) {
        int dx = at(&a, t).dx;
        if (dx < lowest) lowest = dx;
        if (dx > highest) highest = dx;
    }
    CHECK(lowest == -CURSOR_REFUSE_PX && highest == CURSOR_REFUSE_PX);
    CHECK(at(&a, 3000 + CURSOR_REFUSE_MS).dx == 0 && !a.refused);

    /* ---- the spinner: one turn in 0.9 s ---- */
    CHECK(cursor_anim_look(&a, CURSOR_SPIN_FRAMES, 9000).frame == cursor_anim_look(&a, CURSOR_SPIN_FRAMES, 9900).frame);
    CHECK(cursor_anim_look(&a, CURSOR_SPIN_FRAMES, 9000).frame != cursor_anim_look(&a, CURSOR_SPIN_FRAMES, 9075).frame);

    /* ---- shake to find ---- */
    a = (struct cursor_anim){ 0 };
    uint32_t t = 10000;
    int x = 400;
    cursor_anim_motion(&a, x, false, t);
    for (int i = 0; i < 12; i++, t += 80) cursor_anim_motion(&a, x += i % 2 ? -100 : 100, false, t);
    CHECK(a.large);
    CHECK(at(&a, t + 100).large == CURSOR_LARGE_STEPS);
    uint32_t end = a.large_end;
    CHECK(at(&a, end + CURSOR_STEP_MS * 2).large > 0 && at(&a, end + CURSOR_STEP_MS * 2).large < CURSOR_LARGE_STEPS);
    CHECK(at(&a, end + 1000).large == 0 && !a.large);

    /* short strokes, slow strokes and dragging are not a shake */
    a = (struct cursor_anim){ 0 };
    for (int i = 0; i < 20; i++, t += 40) cursor_anim_motion(&a, 400 + (i % 2 ? 10 : 0), false, t);
    CHECK(!a.large);
    for (int i = 0; i < 20; i++, t += 500) cursor_anim_motion(&a, 400 + (i % 2 ? 200 : 0), false, t);
    CHECK(!a.large);
    for (int i = 0; i < 20; i++, t += 60) cursor_anim_motion(&a, 400 + (i % 2 ? 200 : 0), true, t);
    CHECK(!a.large);

    /* across a wrap of the clock */
    a = (struct cursor_anim){ 0 };
    cursor_anim_press(&a, 0xFFFFFFF0u);
    CHECK(at(&a, 0x40).size == CURSOR_PRESS_TO);

    /* when the display server has to look again without any input (cursor_anim_next) */
    a = (struct cursor_anim){ 0 };
    CHECK(cursor_anim_next(&a, 1, 1000) == UINT32_MAX);     /* at rest: never */
    CHECK(cursor_anim_next(&a, 8, 1000) <= CURSOR_SPIN_STEP_MS && cursor_anim_next(&a, 8, 1000) > 0);
    cursor_anim_press(&a, 1000);
    CHECK(cursor_anim_next(&a, 1, 1000) == CURSOR_STEP_MS);
    at(&a, 1000 + CURSOR_PRESS_MS + CURSOR_GROW_MS);
    CHECK(cursor_anim_next(&a, 1, 2000) == UINT32_MAX);

    /* ---- scaling ---- */
    uint32_t src[16], dst[64];
    for (int i = 0; i < 16; i++) src[i] = 0xFF204060;
    int w, h;
    cursor_scale(src, 4, 4, dst, 8, 100, 100, &w, &h);
    CHECK(w == 4 && h == 4 && dst[0] == 0xFF204060 && dst[15] == 0xFF204060);
    cursor_scale(src, 4, 4, dst, 8, 1, 2, &w, &h);
    CHECK(w == 2 && h == 2 && dst[0] == 0xFF204060);
    cursor_scale(src, 4, 4, dst, 8, 3, 1, &w, &h);
    CHECK(w == 8 && h == 8);                                /* cut at the room there is */
    for (int i = 0; i < 16; i++) src[i] = i % 4 < 2 ? 0xFFFFFFFF : 0x00000000;
    cursor_scale(src, 4, 4, dst, 8, 3, 4, &w, &h);
    for (int i = 0; i < w * h; i++) CHECK(!(dst[i] >> 24) || (dst[i] & 0xFFFFFF) == 0xFFFFFF);  /* no dark fringe */

    printf("cursor: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
