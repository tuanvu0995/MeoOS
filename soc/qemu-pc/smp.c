/* The other processors of a PC (docs/kernel/smp.md, "amd64"): which there are (the ACPI MADT), and how one is started
 * with INIT and SIPI through a page below 1 MB (arch/x86_64/start.S, ap_trampoline). One core at a time, only
 * to APIC IDs the MADT lists as enabled, never a broadcast; a core that does not arrive is put back to sleep
 * and left out. */
#include "kernel.h"
#include "bootinfo.h"
#include "layout.h"
#include "soc.h"
#include "igd_guard.h"
#include "acpi_tables.h"
#include <stddef.h>

#define LOW_END         0xa0000ull      /* conventional memory ends here at the latest */
#define PARAMS          0xf00           /* in the page: what start.S reads (AP_P there) */
#define STAGE           0xff8           /* AP_STAGE there: how far the core got */
#define ARRIVE_US       100000

#define ICR_INIT        0x4500u
#define ICR_SIPI        0x4600u         /* | page number of the code */
#define ICR_FIXED       0x4000u         /* | vector */

struct ap_params {                      /* the offsets are start.S's */
    uint32_t tables, cr4, efer_lo, efer_hi, cr0, pad;
    uint64_t cr3, stack, entry, cpu;
};
_Static_assert(offsetof(struct ap_params, cr3) == 24 && offsetof(struct ap_params, cpu) == 48, "start.S");

extern uint8_t ap_trampoline[], ap_trampoline_end[], ap_start64[];
extern uint64_t boot_pml4[512];

static uint32_t apic_of[MAX_CPUS];      /* by our core number; [0] is the boot processor */
static int ncores = 1;
static uint64_t page;                   /* physical address of the start page, 0: none */
static uint64_t *tables;                /* four pages, below 4 GB */

static const void *map(void *ctx, uint64_t phys, size_t n)
{
    (void)ctx;
    return arch_map_io(phys, n, IO_CACHED);
}

/* The highest free page below 1 MB. Nothing else allocates there: the heap and the page pool begin above. */
static uint64_t start_page(void)
{
    uint64_t best = 0;
    for (uint32_t i = 0; i < boot_info.nmem; i++) {
        const struct boot_mem *m = &boot_info.mem[i];
        if (m->type != BOOT_MEM_USABLE) continue;
        uint64_t a = (m->base + 0xfff) & ~0xfffull, b = (m->base + m->size) & ~0xfffull;
        if (b > LOW_END) b = LOW_END;
        if (a < 0x1000) a = 0x1000;
        if (b > a && b - 0x1000 > best) best = b - 0x1000;
    }
    return best;
}

/* The tables a core starts on: the kernel's half as it is, and the start page at its own address, where it can
 * be run and not written (the direct map writes it, and cannot run it). */
static bool start_tables(void)
{
    uint8_t *mem = kmalloc_low(5 * 4096, OWNER_KERNEL);
    if (!mem) return false;
    tables = (uint64_t *)(((uintptr_t)mem + 4095) & ~(uintptr_t)4095);
    memset(tables, 0, 4 * 4096);
    uint64_t *pml4 = tables, *pdpt = tables + 512, *pd = tables + 1024, *pt = tables + 1536;
    pml4[0] = virt_to_phys(pdpt) | 3;
    pdpt[0] = virt_to_phys(pd) | 3;
    pd[0] = virt_to_phys(pt) | 3;
    pt[page >> 12] = page | 1;
    for (int i = 256; i < 512; i++) pml4[i] = boot_pml4[i];
    return true;
}

int platform_cpu_count(void)
{
    static struct acpi_cpus list;
    if (!lapic_ready()) return 1;
    acpi_cpus_parse(boot_info.rsdp, map, NULL, &list);
    if (list.why) { kprintf("[smp] one core: %s\n", list.why); return 1; }
    page = start_page();
    if (!page || ap_trampoline_end - ap_trampoline > PARAMS || !start_tables()) {
        kprintf("[smp] one core: no page below 1 MB to start the others from\n");
        return 1;
    }
    apic_of[0] = lapic_id();
    unsigned over = list.more, high = 0;        /* left out: beyond MAX_CPUS; an APIC ID only x2APIC mode reaches */
    for (unsigned i = 0; i < list.n; i++) {
        uint32_t id = list.apic_id[i];
        if (id == apic_of[0]) continue;
        if (id > 0xfe && !lapic_x2()) high++;
        else if (ncores == MAX_CPUS) over++;
        else apic_of[ncores++] = id;
    }
    if (over + high)
        kprintf("[smp] %u processors found, %d used: %u over the limit of %d, %u with an APIC ID above 254 and no x2APIC\n",
                (unsigned)ncores + over + high, ncores, over, MAX_CPUS, high);
    return ncores;
}

bool platform_cpu_start(int cpu, struct task *idle)
{
    uint8_t *code = phys_to_virt(page);
    memcpy(code, ap_trampoline, (size_t)(ap_trampoline_end - ap_trampoline));
    struct ap_params *p = (struct ap_params *)(code + PARAMS);
    uint64_t cr0, cr4, efer = rdmsr(MSR_EFER) & ~(1ull << 10);     /* LMA is the processor's to set */
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    *p = (struct ap_params){ .tables = (uint32_t)virt_to_phys(tables), .cr4 = (uint32_t)cr4, .efer_lo = (uint32_t)efer,
                             .efer_hi = (uint32_t)(efer >> 32), .cr0 = (uint32_t)cr0, .cr3 = virt_to_phys(boot_pml4),
                             .stack = (uintptr_t)idle->sp, .entry = (uintptr_t)ap_start64, .cpu = (uint64_t)cpu };
    x86_ap_stage = code + STAGE;                /* 0 by the copy */
    code[STAGE] = 0;
    smp_mb();
    const struct cpu *c = &cpus[cpu];
    uint64_t began = platform_time_us();
    lapic_send(apic_of[cpu], ICR_INIT);
    platform_delay_us(10000);
    for (int again = 0; again < 2 && !c->started; again++) {
        lapic_send(apic_of[cpu], ICR_SIPI | (uint32_t)(page >> 12));
        for (uint64_t end = platform_time_us() + (again ? ARRIVE_US : 200); !c->started && platform_time_us() < end; )
            arch_cpu_relax();
    }
    if (c->started) {
        /* only said: the MTRRs are the firmware's to keep alike, and nothing here writes them */
        if (x86_ap_mtrr_default != rdmsr(0x2ff))
            kprintf("[smp] cpu %d: its MTRR default is %llx, cpu 0's %llx\n", cpu,
                    (unsigned long long)x86_ap_mtrr_default, (unsigned long long)rdmsr(0x2ff));
        return true;
    }
    kprintf("[smp] cpu %d (APIC ID %u): stage %u of the start after %u ms\n", cpu, apic_of[cpu], code[STAGE],
            (unsigned)((platform_time_us() - began) / 1000));
    lapic_send(apic_of[cpu], ICR_INIT);         /* held: it must not wake later into another core's start page */
    return false;
}

void platform_cpu_init(void)
{
    lapic_secondary_init();
    cpu_clock_init((unsigned)this_cpu()->id);
}

/* Without a local APIC the boot processor ticks by the PIT, which is left as it is. While the deadline of
 * include/igd_guard.h is armed every timer goes on: it is looked at from timer interrupts. */
void platform_cpu_tick(bool on) { if (lapic_ready()) lapic_secondary_tick(on || igd_guard_armed()); }
void platform_timer_sleep(uint64_t us)
{
    if (!lapic_ready()) return;
    if (igd_guard_armed()) lapic_secondary_tick(true);
    else lapic_oneshot(us);
}

/* Interrupts masked */
void x86_ipi_send(int cpu, unsigned vector) { lapic_send(apic_of[cpu], ICR_FIXED | vector); }
void x86_ipi_ack(void) { lapic_eoi(); }
void platform_ipi(int cpu) { x86_ipi_send(cpu, VEC_IPI); }

/* On the boot core, after smp_stop_others(), interrupts on (a core may be waiting for the kernel lock): each
 * started core confirms that it has stopped, and is then held by INIT, so that the next kernel can start it
 * again. The boot core is never sent INIT. */
bool platform_cpus_park(void)
{
    cpumask_t asked = 0;
    irq_state_t f = arch_irq_save();
    for (int i = 1; i < MAX_CPUS; i++)
        if (cpus[i].started) { asked |= (cpumask_t)(1u << i); x86_ipi_send(i, VEC_PARK); }
    arch_irq_restore(f);
    for (uint64_t end = platform_time_us() + ARRIVE_US; (x86_parked() & asked) != asked && platform_time_us() < end; )
        arch_cpu_relax();
    cpumask_t stopped = x86_parked() & asked;
    f = arch_irq_save();
    for (int i = 1; i < MAX_CPUS; i++) {
        if (stopped & (1u << i)) lapic_send(apic_of[i], ICR_INIT);
        else if (asked & (1u << i)) kprintf("[smp] cpu %d did not stop\n", i);
    }
    arch_irq_restore(f);
    return stopped == asked;
}
