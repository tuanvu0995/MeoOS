/* The states of a "frame shown" request (gui/frameshown.c): one outstanding, every way it is answered, and when a
 * ready answer goes ahead of queued events. */
#include "frameshown.h"
#include "test.h"

static struct win_event take(struct frame_req *r)
{
    struct win_event ev;
    fr_take(r, &ev, 16667);
    return ev;
}

int main(void)
{
    struct frame_req r = { 0 };

    SECTION("one request at a time, serials that grow");
    CHECK(fr_ask(&r, 1000) == 1 && fr_pending(&r));
    CHECK(fr_ask(&r, 1001) == -1);
    fr_finish(&r, WIN_FRAME_ESTIMATED, 0x123456789ull, 1002);
    CHECK(!fr_pending(&r) && fr_ask(&r, 1003) == -1);       /* not taken yet */
    struct win_event ev = take(&r);
    CHECK(ev.type == WIN_EV_FRAME && ev.key == 1 && ev.down == WIN_FRAME_ESTIMATED && ev.x == 16667);
    CHECK(ev.ch == 0x23456789u && ev.y == 1);
    CHECK(fr_ask(&r, 1004) == 2);

    SECTION("collected, sent, lost, sent again");
    fr_sent(&r, 1, 5);                                      /* not collected: no effect */
    CHECK(r.state == FR_ASKED);
    fr_collect(&r);
    fr_hide(&r);
    CHECK(r.state == FR_ASKED);
    fr_collect(&r);
    fr_sent(&r, 1, 5);
    CHECK(r.state == FR_SENT && r.mark == 5);
    fr_unsent(&r);
    CHECK(r.state == FR_COLLECTED);

    SECTION("hidden after 100 ms, anything after a second");
    r = (struct frame_req){ 0 };
    fr_ask(&r, 0xFFFFFFF0u);                                /* the clock wraps */
    CHECK(!fr_expired(&r, 0xFFFFFFF0u + 99, true));
    CHECK(fr_expired(&r, 0xFFFFFFF0u + 100, true));
    CHECK(!fr_expired(&r, 0xFFFFFFF0u + 999, false));
    CHECK(fr_expired(&r, 0xFFFFFFF0u + 1000, false));
    fr_collect(&r);
    CHECK(!fr_expired(&r, 0xFFFFFFF0u + 100, true));        /* already on its way */

    SECTION("a request with nothing to publish");
    r = (struct frame_req){ 0 };
    fr_ask(&r, 10);
    r.drop = true;
    fr_collect(&r);
    CHECK(r.state == FR_ASKED && fr_expired(&r, 10, false));

    SECTION("a ready answer is not starved, and no event is lost");
    r = (struct frame_req){ 0 };
    fr_ask(&r, 0);
    fr_finish(&r, WIN_FRAME_NOT_SHOWN, 0, 100);
    CHECK(fr_due(&r, true, 100));
    CHECK(!fr_due(&r, false, 100));
    for (int i = 0; i < FR_PASS_MAX - 1; i++) fr_passed(&r);
    CHECK(!fr_due(&r, false, 100));
    fr_passed(&r);
    CHECK(fr_due(&r, false, 100));
    r.passed = 0;
    CHECK(!fr_due(&r, false, 115));
    CHECK(fr_due(&r, false, 116));

    SECTION("an answer taken without an event");
    r = (struct frame_req){ 0 };
    uint32_t serial = (uint32_t)fr_ask(&r, 0);
    CHECK(!fr_claim(&r, serial));
    CHECK(fr_claim(&r, serial + 1));                        /* not the last one asked */
    fr_finish(&r, WIN_FRAME_ESTIMATED, 5, 5);
    CHECK(fr_claim(&r, serial) && r.state == FR_IDLE && !fr_due(&r, true, 100));
    CHECK(fr_claim(&r, serial));                            /* read as an event meanwhile: still answered */

    return test_end("frameshown_test");
}
