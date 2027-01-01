/* x86-64: the kernel and its tasks in ring 0, the programs of user processes in ring 3 */
#pragma once
#include <stdint.h>
#include "layout.h"

#define ARCH_NAME "amd64"
#define ARCH_UNAME "x86_64"             /* what uname reports as the machine */
#define ARCH_ELF_MACHINE 62             /* EM_X86_64: the only programs the loader accepts */

/* The user address space (include/mm.h): the whole lower half. Programs are linked low, as x86-64 code is by
 * default (and Linux's ET_EXEC programs are). */
#define USER_BASE   0x400000ull
#define USER_TOP    0x800000000000ull   /* 128 TB */
/* The low window (include/mm.h): programs linked below USER_BASE, as some are at 2 MB. Such a program may go on
 * past USER_BASE, up to where the font atlas lies. */
#define USER_LOW_BASE 0x200000ull
#define USER_LOW_END  (USER_BASE + 0x38000000ull)

/* Frequency of the counter user code reads for the time (the TSC); the platform measures it */
extern uint64_t x86_tsc_hz;
static inline uint64_t arch_counter_hz(void) { return x86_tsc_hz; }

typedef unsigned long irq_state_t;      /* RFLAGS as read by arch_irq_mask() */

/* Interrupt masking on this core only. Portable code uses arch_irq_save/restore/enable from hal.h, which
 * add the kernel lock (include/smp.h); these are the raw operations they are built from. */
__attribute__((always_inline)) static inline irq_state_t arch_irq_mask(void)
{
    irq_state_t f;
    __asm__ volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(f) : : "memory");
    return f;
}
__attribute__((always_inline)) static inline void arch_irq_unmask(irq_state_t f)     /* back to the state f */
{
    if (f & 0x200) __asm__ volatile("sti" : : : "memory");
}
__attribute__((always_inline)) static inline void arch_irq_on(void)
{
    __asm__ volatile("sti" : : : "memory");
}
__attribute__((always_inline)) static inline int arch_irq_flags_on(irq_state_t f)    /* were interrupts on in f? */
{
    return (f & 0x200) != 0;
}
__attribute__((always_inline)) static inline int arch_irq_enabled(void)
{
    irq_state_t f;
    __asm__ volatile("pushfq\n\tpopq %0" : "=r"(f) : : "memory");
    return (f & 0x200) != 0;
}

/* Per-core data, reached through the GS base while the kernel runs (swapgs on the way in from ring 3 and out
 * again, start.S and user.S, which know the offsets). One for each core, x86_cpus[] (user.c). */
struct task;
struct x86_cpu {
    struct task *current;               /*  0: arch_current_task() */
    uint64_t     kstack_top;            /*  8: where a system call of the running thread starts its kernel stack */
    uint64_t     user_rsp;              /* 16: the program's stack pointer while the entry switches stacks */
    uint64_t     irq_stack_top;         /* 24: traps of kernel tasks are handled on this stack */
    uint32_t     id;                    /* which core: index in x86_cpus[] and cpus[] */
};
extern struct x86_cpu x86_cpus[];
extern volatile uint8_t *x86_ap_stage;                      /* arch.c */
extern volatile uint64_t x86_ap_mtrr_default;
/* tlb.c. npages from va; 0: every translation that is not global. flush: this core's; shootdown: the others' */
void x86_tlb_flush(uint64_t va, unsigned npages);
void x86_tlb_shootdown(const void *mm, uint64_t va, unsigned npages);
void x86_image_protect(uint64_t va, unsigned npages, bool write, bool exec);   /* mmu.c, with MODULES=1 */
void x86_park(void) __attribute__((noreturn));
uint32_t x86_parked(void);                                  /* cpumask_t: the cores that have stopped */
void x86_ipi_send(int cpu, unsigned vector);                /* the platform's; interrupts masked */
void x86_ipi_ack(void);
__attribute__((always_inline)) static inline struct task *arch_current_task(void)
{
    struct task *t;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(t));
    return t;
}
/* kstack_top of the core this runs on */
__attribute__((always_inline)) static inline void x86_set_cpu_kstack(uint64_t top)
{
    __asm__ volatile("movq %0, %%gs:8" : : "r"(top) : "memory");
}
__attribute__((always_inline)) static inline void arch_set_current_task(struct task *t)
{
    __asm__ volatile("movq %0, %%gs:0" : : "r"(t) : "memory");
}
__attribute__((always_inline)) static inline void arch_cpu_relax(void) { __asm__ volatile("pause" : : : "memory"); }

/* Saved context on the task stack, in 64-bit words (matches start.S and user.S): the general registers, the
 * vector and error code pushed by the stub, then what the CPU pushed. The frame is the same for every trap and
 * for a system call. The six argument registers of a system call come first, in order: a SYSCALL_FRAME()
 * handler (include/proc.h) reads its arguments as words 0 to 5. */
enum { F_RDI = 0, F_RSI, F_RDX, F_R10, F_R8, F_R9, F_RAX, F_RBX, F_RCX, F_RBP, F_R11, F_R12, F_R13, F_R14, F_R15,
       F_VECTOR, F_ERR, F_RIP, F_CS, F_RFLAGS, F_RSP, F_SS, F_WORDS };

/* Segment selectors (GDT in start.S). User data sits before user code: the order sysret needs. */
enum { SEG_KCODE = 0x08, SEG_KDATA = 0x10, SEG_UDATA = 0x18, SEG_UCODE = 0x20, SEG_TSS = 0x28 };

/* Lines 0-15 are the 8259's, 32 is the interrupt between processors (soc/qemu-pc/smp.c). VEC_TLB and VEC_PARK
 * are handled before anything takes the kernel lock (trap.c, tlb.c). */
enum { VEC_IRQ0 = 32, VEC_IRQS = 48, VEC_IPI = VEC_IRQ0 + 32, VEC_TLB, VEC_PARK, VEC_YIELD = 0x80 };

/* Device registers (memory mapped): one access of exactly the given width, never merged or split by the
 * compiler. Same names and signatures on every architecture, so shared drivers use these. */
#define ARCH_MMIO(bits, type) \
    __attribute__((always_inline)) static inline type mmio_read##bits(uintptr_t a) \
    { return *(volatile type *)a; } \
    __attribute__((always_inline)) static inline void mmio_write##bits(uintptr_t a, type v) \
    { *(volatile type *)a = v; }
ARCH_MMIO(8, uint8_t)
ARCH_MMIO(16, uint16_t)
ARCH_MMIO(32, uint32_t)
#undef ARCH_MMIO

/* I/O ports */
static inline void outb(uint16_t port, uint8_t v)  { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
static inline void outw(uint16_t port, uint16_t v) { __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port)); }
static inline void outl(uint16_t port, uint32_t v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port)); }
static inline uint8_t  inb(uint16_t port) { uint8_t v;  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline uint16_t inw(uint16_t port) { uint16_t v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline uint32_t inl(uint16_t port) { uint32_t v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port)); return v; }

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

#define MSR_EFER    0xC0000080u
#define MSR_PAT     0x277u
#define PAT_VALUE   0x0007040600070106ull   /* what mmu.c's cache bits select; the same on every core */
static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(msr));
}

static inline void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

/* Kernel virtual and physical addresses (layout.h). The kernel does not run identity mapped: anything given
 * to a device (DMA buffers, ring addresses) goes through virt_to_phys(), and physical addresses from
 * firmware tables or BARs are reached with arch_map_io() or, for RAM, phys_to_virt(). These replace the
 * one-offset versions of hal.h: the image and the rest of RAM are mapped at different places. */
#define ARCH_OWN_VIRT_TO_PHYS
extern uint64_t x86_kernel_phys;        /* where the image is in physical memory */
static inline uint64_t virt_to_phys(const void *v)
{
    uint64_t a = (uint64_t)(uintptr_t)v;
    return a >= KERNEL_VMA ? a - KERNEL_VMA + x86_kernel_phys : a - DMAP_BASE;
}
static inline void *phys_to_virt(uint64_t phys) { return (void *)(uintptr_t)(DMAP_BASE + phys); }

/* The first RAM range of the heap, and the usable RAM for the boot log (boot.c) */
void     x86_heap_range(uintptr_t *base, uintptr_t *end);
bool     x86_ram_piece(unsigned n, uint64_t skip, uint64_t skip_size, uintptr_t *base, uintptr_t *end);
uint64_t x86_map_ram(uint64_t lo, uint64_t hi);       /* mmu.c: how far it got */
uint32_t x86_ram_report(void);          /* prints the usable ranges; their sum in MB */

/* Provided by the platform: the arch code calls it for a hardware interrupt, with the IRQ line (vector - 32).
 * The platform handles it and acknowledges it at the interrupt controller. */
void platform_irq(unsigned irq);
