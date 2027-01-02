/* Deep idle with MONITOR/MWAIT on Intel processors: an idle core asks for the deepest C-state that CPUID reports
 * and that keeps the local APIC timer and the TSC running (cstate.c). The package can then reach its deep
 * C-states, which HLT (C1) keeps it out of. No MSR is written; the firmware's package C-state limit still applies. */
#include "kernel.h"
#include "arch.h"
#include "cpuclock.h"
#include "cstate.h"

#define CPUID6_EAX_ARAT         (1u << 2)
#define CPUID6_EAX_HWP          (1u << 7)
#define CPUID80000007_EDX_ITSC  (1u << 8)

static uint32_t hint, ecx;
static volatile uint8_t wake_line[64] __attribute__((aligned(64)));     /* the monitored line: only a write here
                                                                         * would end the wait besides an interrupt */

static bool probe(char *what, int max, bool *tried)
{
    uint32_t r[4];
    struct idle_cpuid c = { .intel = intel_family6() };
    cpuid(0, 0, r);
    uint32_t top = r[0];
    cpuid(1, 0, r);
    c.leaf1_ecx = r[2];
    if (top >= 5) {
        cpuid(5, 0, r);
        c.leaf5_ecx = r[2];
        c.leaf5_edx = r[3];
    }
    uint32_t leaf6 = cpu_leaf6_eax();
    c.arat = leaf6 & CPUID6_EAX_ARAT;
    cpuid(0x80000000, 0, r);
    if (r[0] >= 0x80000007) {
        cpuid(0x80000007, 0, r);
        c.invariant_tsc = r[3] & CPUID80000007_EDX_ITSC;
    }
    int h = mwait_hint(&c);
    if (h == MWAIT_NONE) return false;
    hint = (uint32_t)h;
    ecx = mwait_ecx(&c);
    ksnprintf(what, (size_t)max, "MWAIT hint 0x%02x%s", hint,
              c.arat && c.invariant_tsc ? "" : " (C1: the APIC timer or the TSC stops deeper)");
    /* Processors without HWP (Broadwell and older) use it from the start; those with HWP once it has been
     * measured on one (docs/platforms/cpu-power.md). */
    *tried = !(leaf6 & CPUID6_EAX_HWP);
    return true;
}

static void enter(void)
{
    __asm__ volatile("monitor" : : "a"(wake_line), "c"(0), "d"(0));
    __asm__ volatile("mwait" : : "a"(hint), "c"(ecx) : "memory");
}

const struct cpu_idle_ops intel_mwait = { "Intel MWAIT", probe, enter };
