/* What one core asks of the others without the kernel lock (docs/kernel/smp.md, "amd64"): to drop a translation
 * (TLB shootdown), and to stop for good before the machine is handed on. */
#include "kernel.h"
#include "reliab.h"

/* The request: one at a time, the caller holds the kernel lock. count pages from first; 0: everything that is
 * not global */
static volatile uint64_t first;
static volatile unsigned count;
static volatile uint32_t want[MAX_CPUS], done[MAX_CPUS];
static volatile cpumask_t parked;

#define ANSWER_US   5000000                     /* a virtual core can be kept off its processor for long */

static unsigned core(void)
{
    uint32_t id;
    __asm__ volatile("movl %%gs:32, %0" : "=r"(id));        /* struct x86_cpu, id */
    return id;
}

/* npages 0: a load of CR3, which drops user pages and leaves global ones; those go one by one with invlpg */
void x86_tlb_flush(uint64_t va, unsigned npages)
{
    for (unsigned i = 0; i < npages; i++)
        __asm__ volatile("invlpg (%0)" : : "r"(va + i * 4096ull) : "memory");      /* global pages too */
    if (!npages) {
        uint64_t cr3;
        __asm__ volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=r"(cr3) : : "memory");
    }
}

/* This core's part of a request, if there is one. From the interrupt, and from every wait that has interrupts
 * off: it takes no lock. */
void arch_spin_poll(void)
{
    unsigned i = core();
    uint32_t w = __atomic_load_n(&want[i], __ATOMIC_ACQUIRE);
    if (w == done[i]) return;
    x86_tlb_flush(first, count);
    __atomic_store_n(&done[i], w, __ATOMIC_RELEASE);
}

/* Ask the cores that have mm loaded (NULL: all) and wait for each up to ANSWER_US. Returns those that did not
 * answer. */
static cpumask_t round_trip(const void *mm, uint64_t va, unsigned npages)
{
    irq_state_t f = arch_irq_save();
    unsigned me = core();
    cpumask_t asked = 0, silent = 0;
    first = va;
    count = npages;
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        /* who has it loaded, also a core that smp_stop_others() has marked as out but not switched away yet */
        if (i == me || (mm ? cpus[i].mm != mm : !cpus[i].online)) continue;
        __atomic_store_n(&want[i], want[i] + 1, __ATOMIC_RELEASE);
        asked |= (cpumask_t)(1u << i);
        x86_ipi_send((int)i, VEC_TLB);
    }
    uint64_t end = asked ? platform_time_us() + ANSWER_US : 0;
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        if (!(asked & (1u << i))) continue;
        while (__atomic_load_n(&done[i], __ATOMIC_ACQUIRE) != want[i] && platform_time_us() <= end) arch_cpu_relax();
        if (done[i] != want[i]) silent |= (cpumask_t)(1u << i);
    }
    arch_irq_restore(f);
    return silent;
}

void x86_tlb_shootdown(const void *mm, uint64_t va, unsigned npages)
{
    cpumask_t silent = round_trip(mm, va, npages);
    if (silent) {                               /* going on would leave freed memory mapped there */
        kprintf("[smp] cores %x did not drop a translation: the system cannot go on\n", silent);
        kpanic_arm();                           /* in a system call a fault would end the task and no more */
        __builtin_trap();
    }
}

bool platform_cpus_answer(void)
{
    cpumask_t silent = round_trip(NULL, 0, 1);
    if (silent) kprintf("[smp] cores %x do not answer\n", silent);
    return !silent;
}

/* The handler of VEC_PARK: say so, and never run again. INIT follows. */
void x86_park(void)
{
    __atomic_or_fetch(&parked, (cpumask_t)(1u << core()), __ATOMIC_SEQ_CST);
    for (;;) __asm__ volatile("cli\n\thlt");
}

cpumask_t x86_parked(void) { return __atomic_load_n(&parked, __ATOMIC_SEQ_CST); }
