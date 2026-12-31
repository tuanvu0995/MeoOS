/* The search for what differs in a row (gui/rowspan.h). picture_sync() compares a row and then looks for where it
 * differs, while the app that owns it may write it: by then the two can be equal. An unbounded search then ran out
 * of the row, and the copy got a negative length. The rows here are allocated to their exact size, so the address
 * sanitizer reports any read outside them. */
#include <stdlib.h>
#include "rowspan.h"
#include "test.h"

#define W 16

int main(void)
{
    uint32_t *a = calloc(W, 4), *b = calloc(W, 4);
    int l, r;

    SECTION("a row that is equal by the time it is searched");
    CHECK(!row_span(a, b, 0, W, &l, &r));
    CHECK(l == r && l >= 0 && r <= W);
    CHECK(!row_span(a, b, 5, 9, &l, &r) && l == r && l >= 5 && r <= 9);
    CHECK(!row_span(a, b, 7, 7, &l, &r) && l == 7 && r == 7);

    SECTION("one pixel, at every place");
    for (int i = 0; i < W; i++) {
        b[i] = 1;
        CHECK(row_span(a, b, 0, W, &l, &r) && l == i && r == i + 1);
        b[i] = 0;
    }

    SECTION("the ends, and what lies outside the range");
    b[2] = b[12] = 1;
    CHECK(row_span(a, b, 0, W, &l, &r) && l == 2 && r == 13);
    CHECK(!row_span(a, b, 3, 12, &l, &r) && l == r);

    free(a);
    free(b);
    return test_end("rowspan_test");
}
