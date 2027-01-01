/* The medium of a card reader (drivers/usb/medium.h): make -C tests/host */
#include "medium.h"
#include "test.h"

int main(void)
{
    SECTION("what TEST UNIT READY says");
    CHECK(medium_of(0, -1, -1) == MEDIUM_READY);
    CHECK(medium_of(1, 2, 0x3a) == MEDIUM_NONE);        /* not ready, medium not present */
    CHECK(medium_of(1, 2, 0x04) == MEDIUM_WAIT);        /* not ready, becoming ready */
    CHECK(medium_of(1, 6, 0x28) == MEDIUM_CHANGED);     /* unit attention, medium may have changed */
    CHECK(medium_of(1, 6, 0x29) == MEDIUM_CHANGED);     /* unit attention, reset */
    CHECK(medium_of(1, 3, 0x11) == MEDIUM_ERROR);
    CHECK(medium_of(1, -1, -1) == MEDIUM_ERROR);        /* failed and does not say why */
    CHECK(medium_of(-1, -1, -1) == MEDIUM_ERROR);

    SECTION("an empty reader: a card put in is taken, nothing else");
    CHECK(medium_poll(false, false, MEDIUM_READY) == MEDIUM_TAKE);
    CHECK(medium_poll(false, false, MEDIUM_NONE) == MEDIUM_KEEP);
    CHECK(medium_poll(false, false, MEDIUM_WAIT) == MEDIUM_KEEP);
    CHECK(medium_poll(false, false, MEDIUM_CHANGED) == MEDIUM_KEEP);    /* the next look sees it ready */
    CHECK(medium_poll(false, false, MEDIUM_ERROR) == MEDIUM_KEEP);

    SECTION("a card in use: dropped when pulled or changed");
    CHECK(medium_poll(true, false, MEDIUM_READY) == MEDIUM_KEEP);
    CHECK(medium_poll(true, false, MEDIUM_NONE) == MEDIUM_DROP);
    CHECK(medium_poll(true, false, MEDIUM_CHANGED) == MEDIUM_DROP);
    CHECK(medium_poll(true, true, MEDIUM_READY) == MEDIUM_DROP);        /* a read saw the change first */
    CHECK(medium_poll(true, false, MEDIUM_WAIT) == MEDIUM_KEEP);
    CHECK(medium_poll(true, false, MEDIUM_ERROR) == MEDIUM_KEEP);       /* a busy moment is no pulled card */
    return test_end("usb_medium_test");
}
