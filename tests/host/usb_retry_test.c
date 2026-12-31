/* When a USB port that failed is tried again (drivers/usb/retry.h): make -C tests/host */
#include "retry.h"
#include "test.h"

int main(void)
{
    struct usb_retry r = { 0, 0 };
    SECTION("nothing failed: nothing to try");
    CHECK(!usb_retry_due(&r, 0) && !usb_retry_due(&r, 1000000));

    SECTION("growing pauses, then every 30 seconds");
    static const uint32_t pause[] = { 2000, 5000, 10000, 30000, 30000, 30000 };
    uint32_t now = 1000;
    for (unsigned i = 0; i < sizeof(pause) / sizeof(pause[0]); i++) {
        usb_retry_failed(&r, now);
        CHECK(!usb_retry_due(&r, now + pause[i] - 1));
        CHECK(usb_retry_due(&r, now + pause[i]));
        now += pause[i];
    }

    SECTION("a clock that wraps");
    r = (struct usb_retry){ 0, 0 };
    usb_retry_failed(&r, 0xffffff00u);
    CHECK(!usb_retry_due(&r, 0xffffffffu));
    CHECK(usb_retry_due(&r, 0xffffff00u + 2000));
    return test_end("usb_retry_test");
}
