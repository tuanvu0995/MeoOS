/* GIC interrupt controller (version 2 or 3, detected at boot) and the ARM generic (virtual) timer used as the scheduler tick.
 * With several cores: device interrupts (SPIs) all go to core 0. Each core has its own CPU interface,
 * its own timer interrupt (a PPI) and, on version 3, its own redistributor; gic_cpu_init() sets them up
 * on the core itself. SGI 0 is the interrupt one core sends another. */
#include "kernel.h"
#include "soc.h"

#define GICD_CTLR       (GICD_BASE + 0x000)
#define GICD_IGROUPR    (GICD_BASE + 0x080)
#define GICD_ISENABLER  (GICD_BASE + 0x100)
#define GICD_ITARGETSR  (GICD_BASE + 0x800)
#define GICD_SGIR       (GICD_BASE + 0xf00)     /* version 2: send an SGI */
/* GICv2 CPU interface (memory mapped) */
#define GICC_CTLR       (GICC_BASE + 0x000)
#define GICC_PMR        (GICC_BASE + 0x004)
#define GICC_IAR        (GICC_BASE + 0x00c)
#define GICC_EOIR       (GICC_BASE + 0x010)
/* GICv3 redistributor of the calling core: control frame, then the SGI/PPI frame 64 KB above it */
#define GICR_WAKER      (gicr() + 0x014)
#define GICR_IGROUPR0   (gicr() + 0x10000 + 0x080)
#define GICR_ISENABLER0 (gicr() + 0x10000 + 0x100)
/* GICv3 CPU interface (system registers; named by encoding so any assembler accepts them) */
#define ICC_PMR_EL1     "S3_0_C4_C6_0"
#define ICC_IAR1_EL1    "S3_0_C12_C12_0"
#define ICC_EOIR1_EL1   "S3_0_C12_C12_1"
#define ICC_SRE_EL1     "S3_0_C12_C12_5"
#define ICC_SGI1R_EL1   "S3_0_C12_C11_5"
#define ICC_IGRPEN1_EL1 "S3_0_C12_C12_7"

#define SYS_READ(reg)      ({ uint64_t v_; __asm__ volatile("mrs %0, " reg : "=r"(v_)); v_; })
#define SYS_WRITE(reg, v)  __asm__ volatile("msr " reg ", %0\n\tisb" : : "r"((uint64_t)(v)))

/* QEMU emulates either version (-M virt,gic-version=2|3); hardware virtualization (HVF) offers only
 * version 3. The CPU says which CPU interface it has: ID_AA64PFR0_EL1.GIC is non-zero when the
 * system register interface of version 3 exists. */
static bool gic_v3;
static uint64_t timer_freq, timer_reload;     /* counter ticks per second (CNTFRQ_EL0) and per scheduler tick */

/* Version 2 has 8 CPU interfaces; the redistributor region of version 3 on this machine holds 123 frames */
_Static_assert(MAX_CPUS <= 8, "GICv2 addresses at most 8 cores");

/* The redistributor of the calling core. Before the scheduler runs there is only the boot core. */
static uintptr_t gicr(void)
{
    return GICR_BASE + (current_task ? (uintptr_t)this_cpu()->id * GICR_STRIDE : 0);
}

void gic_init(void)
{
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timer_freq));  /* the counter is read (timeouts) before the tick starts */
    gic_v3 = (SYS_READ("id_aa64pfr0_el1") >> 24) & 0xf;
    if (gic_v3) mmio_write32(GICD_CTLR, (1u << 4) | (1u << 1)); /* ARE_NS (affinity routing), EnableGrp1NS */
    else mmio_write32(GICD_CTLR, 1);
    gic_cpu_init();
}

void gic_cpu_init(void)
{
    if (!gic_v3) {
        mmio_write32(GICC_PMR, 0xff);
        mmio_write32(GICC_CTLR, 1);
    } else {
        SYS_WRITE(ICC_SRE_EL1, SYS_READ(ICC_SRE_EL1) | 1);         /* use the system register interface */
        mmio_write32(GICR_WAKER, mmio_read32(GICR_WAKER) & ~2u);    /* ProcessorSleep = 0: wake the redistributor */
        while (mmio_read32(GICR_WAKER) & 4u) { }                    /* until ChildrenAsleep clears */
        SYS_WRITE(ICC_PMR_EL1, 0xff);
        SYS_WRITE(ICC_IGRPEN1_EL1, 1);
    }
    gic_enable(IRQ_IPI);
    gic_enable(IRQ_TIMER_VIRT);     /* the timer itself stays off until timer_start() / timer_enable() */
}

/* Version 2 names the target by its CPU interface number, which on this machine is the core's index;
 * version 3 by the affinity fields of its MPIDR (Aff0 as a bit in the target list). */
void gic_send_ipi(int cpu, uint64_t mpidr)
{
    if (!gic_v3) { mmio_write32(GICD_SGIR, (1u << (16 + cpu)) | IRQ_IPI); return; }
    uint64_t v = (uint64_t)IRQ_IPI << 24 | 1u << (mpidr & 0xf);
    v |= (mpidr >> 8 & 0xff) << 16 | (mpidr >> 16 & 0xff) << 32 | (mpidr >> 32 & 0xff) << 48;
    SYS_WRITE(ICC_SGI1R_EL1, v);
}

/* Version 3: every interrupt we use is put in group 1, the group that is delivered as an IRQ.
 * SPIs keep their reset route (GICD_IROUTER = 0: CPU 0). */
void gic_enable(unsigned irq)
{
    uint32_t bit = 1u << (irq % 32);
    if (gic_v3 && irq < 32) {                                   /* SGI/PPI: owned by the core's redistributor */
        mmio_write32(GICR_IGROUPR0, mmio_read32(GICR_IGROUPR0) | bit);
        mmio_write32(GICR_ISENABLER0, bit);
        return;
    }
    if (gic_v3) mmio_write32(GICD_IGROUPR + 4 * (irq / 32), mmio_read32(GICD_IGROUPR + 4 * (irq / 32)) | bit);
    else if (irq >= 32) mmio_write8(GICD_ITARGETSR + irq, 1);   /* SPI: deliver to CPU 0 */
    mmio_write32(GICD_ISENABLER + 4 * (irq / 32), bit);
}

/* Acknowledge and end an interrupt. The low 10 bits of the acknowledged value are the interrupt number
 * (1020-1023 mean "nothing pending"); version 2 adds the sending core for an SGI, and wants the whole
 * value back at the end. */
uint32_t gic_ack(void)
{
    return gic_v3 ? (uint32_t)SYS_READ(ICC_IAR1_EL1) & 0xffffff : mmio_read32(GICC_IAR) & 0x1fff;
}
void gic_eoi(uint32_t ack)
{
    if (gic_v3) SYS_WRITE(ICC_EOIR1_EL1, ack);
    else mmio_write32(GICC_EOIR, ack);
}

static inline uint64_t cntvct(void)
{
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

void timer_start(void)
{
    timer_reload = timer_freq / TICK_HZ;
    timer_enable(true);
}

/* Each core has its own virtual timer. It fires when the counter reaches the compare value. */
static void timer_compare(uint64_t at) { __asm__ volatile("msr cntv_cval_el0, %0" : : "r"(at)); }
static void timer_control(bool on) { __asm__ volatile("msr cntv_ctl_el0, %0" : : "r"((uint64_t)(on ? 1 : 0))); }

/* Turn the calling core's periodic interrupt on or off */
void timer_enable(bool on)
{
    if (on) timer_compare(cntvct() + timer_reload);
    timer_control(on);
}

/* One interrupt in 'us' microseconds (at most about an hour), none for 0 */
void timer_oneshot(uint64_t us)
{
    if (us) timer_compare(cntvct() + (us * timer_freq + 999999) / 1000000);
    timer_control(us != 0);
}

/* The next tick is one period after the time the last one was due, not after now: the rate does not depend on
 * how late the interrupt is handled. Periods that are over already are skipped. */
void timer_ack(void)
{
    uint64_t at, now = cntvct();
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(at));
    at += timer_reload;
    if (at <= now) at += ((now - at) / timer_reload + 1) * timer_reload;
    timer_compare(at);
}

/* Never goes backwards, although the counter can: under QEMU without hardware acceleration it was read up to
 * 125 us lower than a moment before, while the disk was busy (the isb in cntvct() does not prevent it). Code
 * that waits computes "now - start" in unsigned numbers, so one such step made a time limit expire at once.
 * The highest value handed out is kept in one word shared by all processors, raised by compare-and-swap: no
 * lock and no masking of interrupts, so any caller may use it. Steps back are counted (/proc/clock). */
uint64_t timer_now_us(void)
{
    static uint64_t latest;
    uint64_t seen = __atomic_load_n(&latest, __ATOMIC_ACQUIRE);     /* before the counter is read */
    uint64_t c = cntvct(), f = timer_freq;
    uint64_t now = (c / f) * 1000000u + (c % f) * 1000000u / f;
    if (now < seen) {
        __atomic_add_fetch(&time_steps_back, 1, __ATOMIC_RELAXED);
        if (seen - now > time_worst_back_us) time_worst_back_us = (uint32_t)(seen - now);
        return seen;
    }
    while (now > seen)
        if (__atomic_compare_exchange_n(&latest, &seen, now, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return now;
    return seen;                        /* another processor or an interrupt has got further meanwhile */
}
