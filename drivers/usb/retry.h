/* Trying again at a port whose connected device failed both resets (usb.c). Pure, so it is tested on the
 * development computer (tests/host/usb_retry_test.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>

struct usb_retry {
    uint32_t failures;          /* attempts that failed since the device appeared; 0: none */
    uint32_t at;                /* when to try again, in milliseconds since boot (wraps) */
};

/* The pause after the n-th failure in a row (n from 1): 2, 5, 10, then 30 seconds for good */
static inline uint32_t usb_retry_pause_ms(uint32_t n)
{
    return n <= 1 ? 2000 : n == 2 ? 5000 : n == 3 ? 10000 : 30000;
}

static inline void usb_retry_failed(struct usb_retry *r, uint32_t now_ms)
{
    if (r->failures < UINT32_MAX) r->failures++;
    r->at = now_ms + usb_retry_pause_ms(r->failures);
}

static inline bool usb_retry_due(const struct usb_retry *r, uint32_t now_ms)
{
    return r->failures && (int32_t)(now_ms - r->at) >= 0;
}
