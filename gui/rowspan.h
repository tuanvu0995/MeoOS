/* rowspan.h - which pixels of a row differ (picture_sync() in gui/compositor.c). Also built on the host
 * (tests/host/rowspan_test.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The pixels of [x0, x1) from the first that differs to the last one: [*l, *r). False: none does.
 * A row may belong to an app that writes it meanwhile, so what an earlier comparison found says nothing about it
 * now: both searches stay inside [x0, x1), whatever they read. */
static inline bool row_span(const uint32_t *a, const uint32_t *b, int x0, int x1, int *l, int *r)
{
    while (x0 < x1 && a[x0] == b[x0]) x0++;
    while (x1 > x0 && a[x1 - 1] == b[x1 - 1]) x1--;
    *l = x0;
    *r = x1;
    return x0 < x1;
}
