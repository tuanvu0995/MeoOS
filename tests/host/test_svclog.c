/* The rules of a service's log file (kernel/svc_logrule.h). Run with tools/svclog-test.sh. */
#include <stdio.h>
#include "svc_logrule.h"

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failed++; } } while (0)

int main(void)
{
    struct svc_logrule r = { 0 };
    CHECK(svc_log_admit(&r, 100, 10) == 10 && r.dropped == 0);
    CHECK(svc_log_admit(&r, 200, SVC_LOG_WINDOW_BYTES) == SVC_LOG_WINDOW_BYTES - 10);
    CHECK(r.dropped == 10);
    CHECK(svc_log_admit(&r, 300, 5) == 0 && r.dropped == 15);
    CHECK(svc_log_admit(&r, 100 + SVC_LOG_WINDOW_MS, 5) == 5);            /* the next window */

    r = (struct svc_logrule){ .start = 0xfffffff0u, .used = SVC_LOG_WINDOW_BYTES };
    CHECK(svc_log_admit(&r, 0x10, 1) == 0);                               /* the tick counter wrapped: same window */
    CHECK(svc_log_admit(&r, 0xfffffff0u + SVC_LOG_WINDOW_MS, 1) == 1);

    CHECK(!svc_log_rotates(0, 9000, 4096));                               /* an empty file is never renamed */
    CHECK(!svc_log_rotates(4000, 96, 4096));
    CHECK(svc_log_rotates(4000, 97, 4096));
    CHECK(svc_log_rotates(5000, 1, 4096));                                /* the limit was lowered */
    CHECK(svc_log_rotates(1, 0xffffffffu, 4096));                         /* no overflow in the sum */

    printf(failed ? "svclog-test: %d failed\n" : "svclog-test: all ok\n", failed);
    return failed != 0;
}
