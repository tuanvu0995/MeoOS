/* The processor clock logic of the PC (soc/qemu-pc/pstate.c): make -C tests/host */
#include "pstate.h"
#include "test.h"

/* MSR_PLATFORM_INFO with the two ratios that are read; the other fields set, to see that they are ignored */
static uint64_t platform_info(unsigned lowest, unsigned base)
{
    return (uint64_t)lowest << 40 | base << 8 | 0x00ff000030000000ull;
}

int main(void)
{
    SECTION("which path");
    CHECK(clock_path(0x80, 0x80, true) == CLOCK_HWP);           /* Skylake and later: HWP wins */
    CHECK(clock_path(0, 0x80, false) == CLOCK_HWP);
    CHECK(clock_path(0x80, 0x77, true) == CLOCK_EIST);          /* Broadwell: EIST, every leaf 6 bit but HWP */
    CHECK(clock_path(0x80, 0, false) == CLOCK_NONE);            /* not Intel family 6: no PLATFORM_INFO */
    CHECK(clock_path(0x7f, 0x77, true) == CLOCK_NONE);          /* QEMU: neither */
    CHECK(clock_path(0, 0, true) == CLOCK_NONE);

    SECTION("ratio range, i5-5257U: 500 MHz to 2.7 GHz, turbo 3.1 GHz");
    struct cpu_perf_range r;
    CHECK(eist_range(platform_info(5, 27), 0x1f1f, true, &r));
    CHECK(r.lowest == 5 && r.base == 27 && r.highest == 31);
    CHECK(eist_range(platform_info(5, 27), 0x1f1f, false, &r));
    CHECK(r.highest == 27);                                    /* turbo switched off by the firmware */
    CHECK(eist_range(platform_info(5, 27), 0, true, &r));
    CHECK(r.highest == 27);                                    /* no turbo ratio reported */
    CHECK(eist_range(platform_info(5, 27), 0x1a, true, &r));
    CHECK(r.highest == 27);                                    /* a turbo ratio under the base is not used */

    SECTION("ratios that cannot be right: nothing");
    CHECK(!eist_range(0, 0x1f, true, &r));
    CHECK(!eist_range(platform_info(0, 27), 0x1f, true, &r));
    CHECK(!eist_range(platform_info(5, 0), 0x1f, true, &r));
    CHECK(!eist_range(platform_info(28, 27), 0x1f, true, &r));

    SECTION("IA32_PERF_CTL");
    CHECK(eist_perf_ctl(0, 27) == 0x1b00ull);
    CHECK(eist_perf_ctl(0x100001c2bull, 5) == 0x100000500ull);   /* bit 32 and above kept, old ratio and VID gone */
    return test_end("pstate_test");
}
