/* The processor power front's choices (kernel/cpupolicy.c): make -C tests/host */
#include "cpupolicy.h"
#include "test.h"

int main(void)
{
    SECTION("level for a load, i5-5257U: ratios 5 to 27, turbo 31");
    struct cpu_perf_range r = { 5, 27, 31 };
    CHECK(perf_for_load(&r, 0) == 5);
    CHECK(perf_for_load(&r, 1) == 6);                           /* rounded up */
    CHECK(perf_for_load(&r, 400) == 16);
    CHECK(perf_for_load(&r, 799) == 27);
    CHECK(perf_for_load(&r, 800) == 31 && perf_for_load(&r, 1000) == 31);
    r = (struct cpu_perf_range){ 20, 20, 20 };
    CHECK(perf_for_load(&r, 0) == 20 && perf_for_load(&r, 500) == 20 && perf_for_load(&r, 1000) == 20);
    r = (struct cpu_perf_range){ 8, 22, 36 };
    for (unsigned b = 0, last = 0; b <= 1000; b++) {            /* never lower for more load, always in range */
        unsigned x = perf_for_load(&r, b);
        CHECK(x >= last && x >= 8 && x <= 36);
        last = x;
    }

    SECTION("setting cpu.idle");
    CHECK(idle_mode("deep") == IDLE_DEEP);
    CHECK(idle_mode("light") == IDLE_LIGHT);
    CHECK(idle_mode("auto") == IDLE_AUTO);
    CHECK(idle_mode("") == IDLE_AUTO && idle_mode(0) == IDLE_AUTO);
    CHECK(idle_mode("deeper") == IDLE_AUTO && idle_mode("dee") == IDLE_AUTO);
    CHECK(idle_deep(IDLE_AUTO, true, true));                    /* Broadwell: MWAIT from the start */
    CHECK(!idle_deep(IDLE_AUTO, true, false));                  /* HWP processors until tried */
    CHECK(idle_deep(IDLE_DEEP, true, false));
    CHECK(!idle_deep(IDLE_LIGHT, true, true));
    CHECK(!idle_deep(IDLE_DEEP, false, true));                  /* nothing to use: QEMU */
    CHECK(!idle_deep(IDLE_AUTO, false, true));
    return test_end("cpupolicy_test");
}
