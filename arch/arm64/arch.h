/* AArch64, EL1 (kernel and tasks share one privilege level, SP_EL1) */
#pragma once
#include <stdint.h>

#define ARCH_NAME "arm64"
#define ARCH_UNAME "aarch64"            /* what uname reports as the machine */
#define ARCH_ELF_MACHINE 183            /* EM_AARCH64: the only programs the loader accepts */

/* The user address space (include/mm.h) */
#define USER_BASE   0x100000000ull      /* 4 GB: programs are linked here; the kernel is mapped below */
#define USER_TOP    0x8000000000ull     /* 512 GB: all that 39-bit addresses reach */
/* The low window, for programs that other toolchains link at a fixed low address (ET_EXEC below USER_BASE): the
 * first gigabyte without its first 2 MB. The kernel maps nothing there once the MMU is on. */
#define USER_LOW_BASE 0x200000ull
#define USER_LOW_END  0x40000000ull

/* Kernel addresses and physical addresses (include/hal.h). RAM from 1 GB to 4 GB is identity mapped (TTBR0: the
 * image, the heap). The first gigabyte (devices) and RAM from 4 GB up are seen through the upper half (TTBR1), at
 * KERNEL_HIGH_BASE plus the physical address, up to 512 GB (39 bits again): the lower addresses are the programs'. */
#define ARCH_OWN_VIRT_TO_PHYS
#define KERNEL_IO_END    0x40000000ull             /* physical: devices lie below, RAM from here */
#define KERNEL_LOW_END   0x100000000ull
#define KERNEL_HIGH_BASE 0xffffff8000000000ull
#define KERNEL_HIGH_END  0x8000000000ull            /* physical: the first address the upper half cannot show */
static inline uint64_t virt_to_phys(const void *p)
{
    uint64_t a = (uint64_t)(uintptr_t)p;
    return a >= KERNEL_HIGH_BASE ? a - KERNEL_HIGH_BASE : a;
}
static inline void *phys_to_virt(uint64_t pa)
{
    return (void *)(uintptr_t)(pa >= KERNEL_IO_END && pa < KERNEL_LOW_END ? pa : KERNEL_HIGH_BASE + pa);
}
/* Maps the RAM from 4 GB up to the physical address `end` into the upper half. Boot, before anybody uses it. */
void arch_map_high_ram(uint64_t end);

/* Frequency of the counter user code reads for the time (CNTVCT_EL0) */
static inline uint64_t arch_counter_hz(void)
{
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz ? hz : 62500000;
}

typedef unsigned long irq_state_t;      /* DAIF as read by arch_irq_mask() */

/* Interrupt masking on this core only. Portable code uses arch_irq_save/restore/enable from hal.h, which
 * add the kernel lock (include/smp.h); these are the raw operations they are built from. */
__attribute__((always_inline)) static inline irq_state_t arch_irq_mask(void)
{
    irq_state_t f;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(f) : : "memory");
    return f;
}
__attribute__((always_inline)) static inline void arch_irq_unmask(irq_state_t f)     /* back to the state f */
{
    __asm__ volatile("msr daif, %0" : : "r"(f) : "memory");
}
__attribute__((always_inline)) static inline void arch_irq_on(void)
{
    __asm__ volatile("msr daifclr, #2" : : : "memory");
}
__attribute__((always_inline)) static inline int arch_irq_flags_on(irq_state_t f)    /* were interrupts on in f? */
{
    return (f & 0x80) == 0;
}
__attribute__((always_inline)) static inline int arch_irq_enabled(void)
{
    irq_state_t f;
    __asm__ volatile("mrs %0, daif" : "=r"(f));
    return (f & 0x80) == 0;
}

/* The running task lives in TPIDR_EL1: one register read, so it cannot be torn by a move to another
 * core. The scheduler sets it at every switch; start.S clears it at boot and loads the idle task of a
 * core that is started later. The trap entry code reads the task's stack pointer and core through it. */
struct task;
__attribute__((always_inline)) static inline struct task *arch_current_task(void)
{
    struct task *t;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(t));
    return t;
}
__attribute__((always_inline)) static inline void arch_set_current_task(struct task *t)
{
    __asm__ volatile("msr tpidr_el1, %0" : : "r"(t));
}
__attribute__((always_inline)) static inline void arch_cpu_relax(void)   /* in a loop that waits for another core */
{
    __asm__ volatile("yield" : : : "memory");
}
/* Entry point of a core started after boot (start.S). It arrives as the boot core did, with the MMU off,
 * and with a pointer to its idle task in x0; the task's sp field holds the top of its stack. It ends in
 * smp_secondary_main(). The platform passes this address to whatever starts a core (PSCI CPU_ON). */
void arch_secondary_entry(void);

/* Device register access. Each access is one plain load or store with a base register and no offset
 * or writeback, written in assembly so the compiler cannot pick another form. A hypervisor that traps
 * device memory (HVF, KVM) decodes the access from the fault syndrome alone, and the CPU only fills
 * that in for these simple forms: a post-indexed or pair access to a device would stop the guest. */
#define ARCH_MMIO(bits, type, reg) \
    __attribute__((always_inline)) static inline type mmio_read##bits(uintptr_t a) \
    { type v; __asm__ volatile("ldr" reg "%w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; } \
    __attribute__((always_inline)) static inline void mmio_write##bits(uintptr_t a, type v) \
    { __asm__ volatile("str" reg "%w0, [%1]" : : "r"(v), "r"(a) : "memory"); }
ARCH_MMIO(8, uint8_t, "b ")
ARCH_MMIO(16, uint16_t, "h ")
ARCH_MMIO(32, uint32_t, " ")
#undef ARCH_MMIO

/* Saved context on the task stack, in 64-bit words (matches start.S): x0..x30, ELR_EL1, SPSR_EL1, SP_EL0 */
enum { F_X0 = 0, F_X1, F_X2, F_X3, F_X29 = 29, F_LR = 30, F_ELR = 31, F_SPSR = 32, F_SP0 = 33, F_WORDS = 34 };

/* Provided by the platform: the arch code calls it when an IRQ is taken. The platform asks the
 * interrupt controller what fired, handles it and acknowledges it (loops until nothing is pending). */
void platform_irq(unsigned unused);
