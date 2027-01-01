/* The Intel deep idle and package energy logic of the PC (soc/qemu-pc/cstate.c): make -C tests/host */
#include "cstate.h"
#include "test.h"

/* A processor with MONITOR/MWAIT, both leaf 5 extensions, an always-running APIC timer and an invariant TSC */
static struct idle_cpuid intel(uint32_t leaf5_edx)
{
    return (struct idle_cpuid){ .leaf1_ecx = 0x7ffafbff, .leaf5_ecx = 3, .leaf5_edx = leaf5_edx,
                                .arat = true, .invariant_tsc = true, .intel = true };
}

int main(void)
{
    SECTION("MWAIT hint");
    struct idle_cpuid c = intel(0x11142120);        /* Broadwell-U: C1 2, C2 1, C3 2, C4 4, C5..C7 1 sub-states */
    CHECK(mwait_hint(&c) == 0x60);
    CHECK(mwait_ecx(&c) == 1);
    c = intel(0x00042120);                          /* a part whose deepest is C4 with 4 sub-states */
    CHECK(mwait_hint(&c) == 0x33);
    c = intel(0x11142120);
    c.arat = false;                                 /* the APIC timer would stop: C1E at most */
    CHECK(mwait_hint(&c) == 0x01);
    c = intel(0x11142120);
    c.invariant_tsc = false;                        /* the TSC would stop: C1E at most */
    CHECK(mwait_hint(&c) == 0x01);
    c = intel(0x00000010);                          /* only C1, one sub-state */
    c.arat = false;
    CHECK(mwait_hint(&c) == 0x00);
    c = intel(0);                                   /* QEMU's emulation: no sub-state anywhere */
    CHECK(mwait_hint(&c) == MWAIT_NONE);
    c = intel(0x11100000);                          /* deep states but none in C1: nothing safe without ARAT */
    c.arat = false;
    CHECK(mwait_hint(&c) == MWAIT_NONE);
    c = intel(0x11142120);
    c.leaf1_ecx &= ~8u;                             /* no MONITOR/MWAIT */
    CHECK(mwait_hint(&c) == MWAIT_NONE);
    c = intel(0x11142120);
    c.leaf5_ecx = 0;                                /* sub-state counts not valid */
    CHECK(mwait_hint(&c) == MWAIT_NONE);
    CHECK(mwait_ecx(&c) == 0);
    c = intel(0x11142120);
    c.intel = false;
    CHECK(mwait_hint(&c) == MWAIT_NONE);
    c = intel(0x11142120);
    c.leaf5_ecx = 1;                                /* no break on masked interrupts: plain MWAIT */
    CHECK(mwait_hint(&c) == 0x60 && mwait_ecx(&c) == 0);

    SECTION("package energy");
    CHECK(rapl_energy_shift(0x000a0e03) == 14);                 /* the usual unit: 61 microjoules */
    CHECK(rapl_uj(0, 16384, 14) == 1000000);
    CHECK(rapl_uj(0xffffc000u, 0x4000, 14) == 2000000);         /* across the wrap */
    CHECK(rapl_uj(5, 5, 14) == 0);
    CHECK(rapl_uj(0, 0xffffffffu, 14) == 262143999938ull);
    return test_end("cstate_test");
}
