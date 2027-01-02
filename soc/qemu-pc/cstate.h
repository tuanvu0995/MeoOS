/* The logic of deep idle with MWAIT (cpuidle_mwait.c): which C-state an idle core asks for; and of the package
 * energy counter (rapl.c). Pure, so it is tested on the development
 * computer (tests/host/cstate_test.c). docs/platforms/cpu-power.md. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* What CPUID says about waiting, read once on the boot core */
struct idle_cpuid {
    uint32_t leaf1_ecx;         /* bit 3: MONITOR and MWAIT */
    uint32_t leaf5_ecx;         /* bit 0: the sub-state counts in EDX are valid; bit 1: an interrupt ends MWAIT
                                 * even while interrupts are masked */
    uint32_t leaf5_edx;         /* 4 bits per MWAIT C-state: how many sub-states C0..C7 have (0 without leaf 5) */
    bool     arat;              /* leaf 6 EAX bit 2: the local APIC timer runs on in every C-state */
    bool     invariant_tsc;     /* leaf 0x80000007 EDX bit 8: the TSC counts at one rate in every C-state */
    bool     intel;             /* GenuineIntel: only Intel's MWAIT hints are read this way */
};

#define MWAIT_NONE      (-1)

/* The MWAIT hint (EAX) for the deepest C-state this system can use: bits 7:4 the C-state less one, bits 3:0 the
 * deepest sub-state of it. A C-state below C1 stops the local APIC timer unless 'arat' and stops or slows the
 * TSC unless 'invariant_tsc'; the kernel needs both (its tick and its clock), so without them the deepest
 * sub-state of C1 is the limit. MWAIT_NONE: no MONITOR/MWAIT, no valid sub-state counts, no C1 sub-state (as in
 * QEMU's emulation) or not Intel. */
int mwait_hint(const struct idle_cpuid *c);

/* The ECX of MWAIT: 1 (an interrupt ends the wait even while masked) when the processor has it, else 0 */
uint32_t mwait_ecx(const struct idle_cpuid *c);

/* Package energy (RAPL). The energy unit from MSR_RAPL_POWER_UNIT bits 12:8: a count is 1/2^n joule. */
unsigned rapl_energy_shift(uint64_t power_unit);

/* Microjoules between two reads of the 32-bit MSR_PKG_ENERGY_STATUS counter, across one wrap */
uint64_t rapl_uj(uint32_t before, uint32_t after, unsigned shift);
