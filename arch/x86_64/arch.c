/* x86-64: descriptor tables, the first frame of a task, CPU entropy */
#include "kernel.h"
#include "bootinfo.h"
#include "bootlog.h"

void mmu_init(void);
void x86_percpu_init(unsigned core);
void x86_ap_main(unsigned core) __attribute__((noreturn));
void x86_user_cpu_init(void);
void x86_set_tss_rsp0(uint64_t top);
void boot_memory(uint64_t magic, uint64_t data);

extern uint64_t gdt[];
extern const uint64_t trap_stubs[82];           /* start.S: vectors 0-79, VEC_YIELD, everything else */
extern uint8_t _irq_stack_top[], _fault_stack_top[];

/* The TSS only supplies stacks: rsp0 for a trap that arrives from ring 3 (the kernel stack of the running
 * process, set on a switch once processes exist) and ist1 for faults that must not use the current stack. */
struct tss {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3, iomap;
} __attribute__((packed));
static struct tss tss[MAX_CPUS];
/* A table of descriptors for each core after the first, which keeps start.S's: they differ in the TSS only */
#define GDT_WORDS (SEG_TSS / 8 + 2)
static uint64_t gdts[MAX_CPUS][GDT_WORDS];
static uint8_t fault_stacks[MAX_CPUS][4096] __attribute__((aligned(16)));
static uint64_t mtrr_default;               /* of the boot processor, only compared */

static struct { uint16_t lo, sel; uint8_t ist, type; uint16_t mid; uint32_t hi, zero; } idt[256];

static void gate(int vec, uint64_t handler, int ist)
{
    idt[vec].lo = (uint16_t)handler;
    idt[vec].sel = SEG_KCODE;
    idt[vec].ist = (uint8_t)ist;
    idt[vec].type = 0x8E;                       /* present, ring 0, interrupt gate: interrupts stay off in the handler */
    idt[vec].mid = (uint16_t)(handler >> 16);
    idt[vec].hi = (uint32_t)(handler >> 32);
}

/* The core's task state segment into its table of descriptors, and into the task register */
static void load_tss(unsigned core, uint64_t *table, uint64_t rsp0, uint64_t ist1)
{
    tss[core].rsp[0] = rsp0;
    tss[core].ist[0] = ist1;
    tss[core].iomap = sizeof(tss[core]);
    uint64_t base = (uint64_t)(uintptr_t)&tss[core], limit = sizeof(tss[core]) - 1;
    table[SEG_TSS / 8] = limit | ((base & 0xffffff) << 16) | (0x89ull << 40) | ((base >> 24 & 0xff) << 56);
    table[SEG_TSS / 8 + 1] = base >> 32;
    __asm__ volatile("ltr %w0" : : "r"((uint16_t)SEG_TSS));
}

volatile uint8_t *x86_ap_stage;             /* the start page's stage byte, where the direct map has it */
volatile uint64_t x86_ap_mtrr_default;      /* of the core started last */

/* A started core, from ap_start64 (start.S): on the idle task's stack, interrupts off, the kernel's tables
 * loaded, CR0, CR4, EFER as on the boot processor. What x86_init() does that is the core's own. */
void x86_ap_main(unsigned core)
{
    *x86_ap_stage = 4;                          /* in C */
    memcpy(gdts[core], gdt, SEG_TSS);
    struct { uint16_t limit; uint64_t base; } __attribute__((packed))
        gdtr = { sizeof(gdts[core]) - 1, (uint64_t)(uintptr_t)gdts[core] },
        idtr = { sizeof(idt) - 1, (uint64_t)(uintptr_t)idt };
    __asm__ volatile("lgdt %0\n\t"
                     "pushq %1\n\t" "leaq 1f(%%rip), %%rax\n\t" "pushq %%rax\n\t" "lretq\n"
                     "1:\n\t" "mov %2, %%ds\n\t" "mov %2, %%es\n\t" "mov %2, %%ss\n\t"
                     "mov %2, %%fs\n\t" "mov %2, %%gs"
                     : : "m"(gdtr), "i"(SEG_KCODE), "r"(SEG_KDATA) : "rax", "memory");
    __asm__ volatile("lidt %0" : : "m"(idtr));
    x86_percpu_init(core);                      /* after the load of GS, which clears its base */
    *x86_ap_stage = 5;                          /* its own descriptor tables and data */
    x86_cpus[core].current = cpus[core].idle;
    x86_cpus[core].irq_stack_top = (uintptr_t)cpus[core].irq_stack_top;
    load_tss(core, gdts[core], x86_cpus[core].irq_stack_top, (uintptr_t)(fault_stacks[core] + sizeof(fault_stacks[core])));
    wrmsr(MSR_PAT, PAT_VALUE);
    /* Nothing here may wait for the kernel lock: the boot core holds it while it waits for this one. So no
     * printing: what is to be said is left for the boot core (soc/qemu-pc/smp.c). */
    x86_ap_mtrr_default = rdmsr(0x2ff);
    *x86_ap_stage = 6;                          /* TSS, PAT */
    x86_user_cpu_init();
    *x86_ap_stage = 7;                          /* set up: it says it has started next */
    smp_secondary_main();
}

/* Called from start.S at the kernel's link address, on the boot stack, before kmain(): the loader's data
 * (physical address) and what kind it is */
void x86_init(uint64_t boot_data, uint64_t boot_magic)
{
    x86_percpu_init(0);                         /* before anything that asks for the current task */
    boot_memory(boot_magic, boot_data);         /* first: the loader's data sits where the heap will be */

    x86_cpus[0].irq_stack_top = (uintptr_t)_irq_stack_top;
    load_tss(0, gdt, (uintptr_t)_irq_stack_top, (uintptr_t)_fault_stack_top);

    for (int v = 0; v < 256; v++) gate(v, trap_stubs[81], 0);
    for (int v = 0; v < 80; v++) gate(v, trap_stubs[v], 0);
    gate(2, trap_stubs[2], 1);                  /* NMI, double fault and machine check get a stack that is */
    gate(8, trap_stubs[8], 1);                  /* always good: a kernel stack overflow is then reported */
    gate(18, trap_stubs[18], 1);                /* instead of resetting the machine */
    gate(VEC_YIELD, trap_stubs[80], 0);
    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) idtr = { sizeof(idt) - 1, (uint64_t)(uintptr_t)idt };
    __asm__ volatile("lidt %0" : : "m"(idtr));

    gate(3, trap_stubs[3], 0);
    idt[3].type = 0xEE;                         /* int3 is a program's to use */
    mmu_init();
    mtrr_default = rdmsr(0x2ff);
    x86_user_cpu_init();
    if (boot_info.bootlog_phys) {               /* the log the UEFI stage started: continue it there */
        void *area = arch_map_io(boot_info.bootlog_phys, BOOTLOG_SIZE, IO_CACHED);
        if (area && bootlog_area_valid(area, BOOTLOG_SIZE)) bootlog_attach(area);
    }
    bootcon_start();                            /* from here the log is on the screen, where there is one */
}

/* Where a trap from ring 3 starts: the kernel stack of the running thread */
void x86_set_tss_rsp0(uint64_t top)
{
    uint32_t core;
    __asm__ volatile("movl %%gs:32, %0" : "=r"(core));      /* struct x86_cpu, id */
    tss[core].rsp[0] = top;
}

/* The kernel links no libgcc (arch.mk): the one helper the compiler calls, on a CPU without POPCNT */
int __popcountdi2(uint64_t v);
int __popcountdi2(uint64_t v)
{
    int n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

void arch_idle(void)
{
    __asm__ volatile("hlt");
}

/* A software interrupt: trap_handler treats it as "reschedule" */
void arch_yield(void)
{
    __asm__ volatile("int $0x80" : : : "memory");
}

void *arch_stack_init(void *stack_top, void (*entry)(void (*fn)(void *), void *arg),
                      void (*fn)(void *), void *arg)
{
    uint64_t top = (uintptr_t)stack_top & ~(uintptr_t)15;
    uint64_t *frame = (uint64_t *)(top - 16 - F_WORDS * sizeof(uint64_t));
    memset(frame, 0, F_WORDS * sizeof(uint64_t));
    frame[F_RDI] = (uint64_t)(uintptr_t)fn;
    frame[F_RSI] = (uint64_t)(uintptr_t)arg;
    frame[F_RIP] = (uint64_t)(uintptr_t)entry;
    frame[F_CS] = SEG_KCODE;
    frame[F_RFLAGS] = 0x202;                    /* interrupts are on when the task starts */
    frame[F_RSP] = top - 8;                     /* as if entry() had been called: the ABI's stack alignment */
    frame[F_SS] = SEG_KDATA;
    return frame;
}

/* The CRC32 instructions came with SSE4.2: CPUID leaf 1, ECX bit 20. They work in the general registers. */
bool arch_has_crc32(void)
{
    uint32_t r[4];
    cpuid(1, 0, r);
    return r[2] >> 20 & 1;
}

/* The brand string: three CPUID leaves of 16 characters, often padded with spaces. Without them, the maker's
 * 12 characters from leaf 0. */
void arch_cpu_name(char *out, size_t n)
{
    uint32_t r[4], text[13] = { 0 };            /* 48 characters and a terminating zero */
    cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000004u) {
        for (uint32_t i = 0; i < 3; i++) cpuid(0x80000002u + i, 0, &text[4 * i]);
    } else {
        cpuid(0, 0, r);
        text[0] = r[1]; text[1] = r[3]; text[2] = r[2];
    }
    const char *s = (const char *)text;
    while (*s == ' ') s++;
    strlcpy(out, *s ? s : "x86-64 processor", n);
    for (size_t len = strlen(out); len && out[len - 1] == ' '; ) out[--len] = 0;
}

/* RDSEED (a true random source) if the CPU has it, else RDRAND; both report failure in the carry flag */
size_t arch_entropy(void *buf, size_t n)
{
    static int kind = -1;                       /* 0 none, 1 RDRAND, 2 RDSEED */
    if (kind < 0) {
        uint32_t r[4];
        cpuid(0, 0, r);
        uint32_t max = r[0];
        cpuid(1, 0, r);
        kind = (r[2] >> 30) & 1;
        if (max >= 7) {
            cpuid(7, 0, r);
            if (r[1] & (1u << 18)) kind = 2;
        }
    }
    if (!kind) return 0;
    uint8_t *p = buf;
    size_t done = 0;
    while (done < n) {
        uint64_t v = 0;
        uint8_t ok = 0;
        for (int tries = 32; tries && !ok; tries--) {
            if (kind == 2) __asm__ volatile("rdseed %0\n\tsetc %1" : "=r"(v), "=qm"(ok) : : "cc");
            else           __asm__ volatile("rdrand %0\n\tsetc %1" : "=r"(v), "=qm"(ok) : : "cc");
            if (!ok) __asm__ volatile("pause");
        }
        if (!ok) break;
        for (int k = 0; k < 8 && done < n; k++) p[done++] = (uint8_t)(v >> (8 * k));
    }
    return done;
}
