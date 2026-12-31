/* The local APIC of the boot processor, used for the scheduler tick and for message-signalled interrupts. A PC
 * started by UEFI may have the PIT's clock gated and the 8259 disconnected, so neither can be relied on. INTx
 * stays on the 8259, which reaches the processor through LINT0; a message (MSI) arrives here directly. */
#include "kernel.h"
#include "soc.h"

#define MSR_APIC_BASE   0x1b
#define APIC_GLOBAL_EN  (1ull << 11)
#define APIC_X2APIC     (1ull << 10)

#define REG_ID          0x20
#define REG_ICR         0x300
#define REG_ICR_HIGH    0x310
#define ICR_PENDING     (1u << 12)
#define REG_TPR         0x80
#define REG_EOI         0xb0
#define REG_SPURIOUS    0xf0
#define REG_LVT_TIMER   0x320
#define REG_LVT_LINT0   0x350
#define REG_LVT_LINT1   0x360
#define REG_TIMER_INIT  0x380
#define REG_TIMER_NOW   0x390
#define REG_TIMER_DIV   0x3e0

#define LVT_MASKED      (1u << 16)
#define LVT_PERIODIC    (1u << 17)
#define DELIVER_EXTINT  0x700u
#define DELIVER_NMI     0x400u
#define VEC_SPURIOUS    (VEC_IRQ0 + 15)         /* the 8259 handler drops it: no line 15 is in service */

static volatile uint8_t *mmio;                  /* NULL in x2APIC mode: the registers are MSRs */

static uint32_t rd(unsigned reg)
{
    return mmio ? *(volatile uint32_t *)(mmio + reg) : (uint32_t)rdmsr(0x800 + (reg >> 4));
}

static void wr(unsigned reg, uint32_t v)
{
    if (mmio) *(volatile uint32_t *)(mmio + reg) = v;
    else wrmsr(0x800 + (reg >> 4), v);
}

void lapic_eoi(void) { wr(REG_EOI, 0); }

static bool enabled, started;                   /* the boot processor's APIC; its tick */
static uint32_t boot_id;
static uint32_t per_tick;                       /* the timer's count for one tick, as measured by the boot processor */

bool lapic_ready(void) { return started; }
bool lapic_x2(void) { return !mmio; }
uint32_t lapic_id(void) { return mmio ? rd(REG_ID) >> 24 : rd(REG_ID); }

/* An interrupt command to one processor, by its APIC ID. Interrupts masked, or nothing else sends. */
void lapic_send(uint32_t apic_id, uint32_t command)
{
    if (!mmio) {
        /* WRMSR to the ICR serialises nothing: without the fences the interrupt can arrive before what was
         * stored for its receiver is visible there */
        __asm__ volatile("mfence\n\tlfence" : : : "memory");
        wrmsr(0x800 + (REG_ICR >> 4), (uint64_t)apic_id << 32 | command);
        return;
    }
    for (int i = 0; (rd(REG_ICR) & ICR_PENDING) && i < 100000; i++) arch_cpu_relax();
    wr(REG_ICR_HIGH, apic_id << 24);
    wr(REG_ICR, command);
}

/* On a started core: its local APIC, taking no interrupt line of the 8259's */
void lapic_secondary_init(void)
{
    uint64_t base = rdmsr(MSR_APIC_BASE);
    wrmsr(MSR_APIC_BASE, base | APIC_GLOBAL_EN | (mmio ? 0 : APIC_X2APIC));
    wr(REG_TPR, 0);
    wr(REG_SPURIOUS, 0x100 | VEC_SPURIOUS);
    wr(REG_LVT_LINT0, LVT_MASKED);
    wr(REG_LVT_LINT1, LVT_MASKED);
}

/* The calling core's tick on or off; the boot processor's stays on */
void lapic_secondary_tick(bool on)
{
    wr(REG_TIMER_DIV, 0x3);
    wr(REG_LVT_TIMER, on ? LVT_PERIODIC | (VEC_IRQ0 + IRQ_TIMER) : LVT_MASKED);
    wr(REG_TIMER_INIT, on ? per_tick : 0);
}

/* One interrupt in 'us' microseconds in place of the tick, none for 0. The count is 32 bits: a longer wait ends
 * early (about a minute at the usual rates) and the caller asks again. */
void lapic_oneshot(uint64_t us)
{
    uint64_t count = (us * per_tick + (1000000 / TICK_HZ) - 1) / (1000000 / TICK_HZ);
    if (count > 0xffffffffu) count = 0xffffffffu;
    wr(REG_TIMER_DIV, 0x3);
    wr(REG_LVT_TIMER, us ? VEC_IRQ0 + IRQ_TIMER : LVT_MASKED);
    wr(REG_TIMER_INIT, (uint32_t)count);
}

/* ---- message-signalled interrupts (include/pci.h) ----
 * A device writes a vector number to an address that names a processor, here always the boot one. Edge
 * triggered, never shared. */
#define MSI_ADDRESS     0xfee00000u
static struct { void (*handler)(void *); void *arg; } msi[MSI_LINES];

int platform_pci_msi(void (*handler)(void *arg), void *arg, uint64_t *addr, uint32_t *data)
{
#ifdef NO_MSI                                   /* a build that keeps every device on INTx or polling */
    return -1;
#endif
    /* The address holds 8 bits of APIC ID, and with interrupt remapping on a plain message is not delivered */
    if (!enabled || boot_id > 0xfe || dmar_irq_remapping()) return -1;
    irq_state_t f = arch_irq_save();
    int slot = 0;
    while (slot < MSI_LINES && msi[slot].handler) slot++;
    if (slot < MSI_LINES) { msi[slot].arg = arg; msi[slot].handler = handler; }
    arch_irq_restore(f);
    if (slot == MSI_LINES) return -1;
    *addr = MSI_ADDRESS | boot_id << 12;
    *data = (uint32_t)(VEC_IRQ0 + MSI_LINE0 + slot);            /* fixed delivery, edge */
    return 0;
}

void platform_pci_msi_free(uint32_t data)
{
    unsigned slot = data - VEC_IRQ0 - MSI_LINE0;
    if (slot >= MSI_LINES) return;
    irq_state_t f = arch_irq_save();
    msi[slot].handler = NULL;
    arch_irq_restore(f);
}

/* platform_irq() for the lines of the messages. One that nobody owns (released, or sent to the kernel that
 * ran before a kexec) is only acknowledged. */
void lapic_msi_irq(unsigned irq)
{
    unsigned slot = irq - MSI_LINE0;
    if (slot < MSI_LINES && msi[slot].handler) msi[slot].handler(msi[slot].arg);
    lapic_eoi();
}

/* No more ticks: the machine is about to be handed to another kernel */
void lapic_stop(void)
{
    if (!started) return;
    wr(REG_LVT_TIMER, LVT_MASKED);
    wr(REG_TIMER_INIT, 0);
}

/* Enable the boot processor's APIC, before any driver asks for an interrupt. Without a usable one there are no
 * messages, and the tick comes from the PIT. */
void lapic_init(void)
{
    uint32_t r[4];
    cpuid(1, 0, r);
    if (!(r[3] & (1u << 9))) return;
    uint64_t base = rdmsr(MSR_APIC_BASE);
    if (!(base & APIC_GLOBAL_EN)) return;
    if (!(base & APIC_X2APIC) && !(mmio = arch_map_io(base & 0xffffff000ull, 0x1000, IO_UNCACHED))) return;

    wr(REG_TPR, 0);
    wr(REG_LVT_TIMER, LVT_MASKED);              /* whatever the firmware left running */
    wr(REG_SPURIOUS, 0x100 | VEC_SPURIOUS);     /* software enable */
    wr(REG_LVT_LINT0, DELIVER_EXTINT);
    wr(REG_LVT_LINT1, DELIVER_NMI);
    boot_id = lapic_id();
    enabled = true;
}

/* Start TICK_HZ timer interrupts on the vector of IRQ_TIMER. False: this processor has no usable APIC. */
bool lapic_timer_start(void)
{
    if (!enabled) return false;
    /* count the timer against the TSC for 10 ms */
    wr(REG_TIMER_DIV, 0x3);                     /* bus clock / 16 */
    wr(REG_LVT_TIMER, LVT_MASKED);
    wr(REG_TIMER_INIT, 0xffffffffu);
    platform_delay_us(10000);
    uint32_t counted = 0xffffffffu - rd(REG_TIMER_NOW);
    per_tick = (uint32_t)((uint64_t)counted * 100 / TICK_HZ);
    if (!per_tick) return false;
    wr(REG_LVT_TIMER, LVT_PERIODIC | (VEC_IRQ0 + IRQ_TIMER));
    wr(REG_TIMER_INIT, per_tick);
    started = true;
    return true;
}
