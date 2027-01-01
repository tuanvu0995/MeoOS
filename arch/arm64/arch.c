#include "kernel.h"

void arch_idle(void)
{
    __asm__ volatile("wfi");
}

/* svc: trap_handler treats it as syscall 0 = yield */
void arch_yield(void)
{
    __asm__ volatile("svc #0" : : : "memory");
}

/* MIDR_EL1: implementer in bits 31-24, part number in bits 15-4. The parts are the processors QEMU offers and the
 * common ones around them; anything else is shown by its number. */
void arch_cpu_name(char *out, size_t n)
{
    static const struct { uint16_t part; const char *name; } arm[] = {
        { 0xd03, "Cortex-A53" },  { 0xd04, "Cortex-A35" },  { 0xd05, "Cortex-A55" },  { 0xd07, "Cortex-A57" },
        { 0xd08, "Cortex-A72" },  { 0xd0b, "Cortex-A76" },  { 0xd0c, "Neoverse N1" }, { 0xd40, "Neoverse V1" },
        { 0xd47, "Cortex-A710" }, { 0xd49, "Neoverse N2" },
    };
    uint64_t midr;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    unsigned maker = (unsigned)(midr >> 24) & 0xff, part = (unsigned)(midr >> 4) & 0xfff;
    if (maker == 0x61) { strlcpy(out, "Apple silicon", n); return; }
    for (unsigned i = 0; maker == 0x41 && i < sizeof(arm) / sizeof(arm[0]); i++)
        if (arm[i].part == part) { ksnprintf(out, n, "ARM %s", arm[i].name); return; }
    ksnprintf(out, n, "ARM64 processor (MIDR 0x%08x)", (unsigned)midr);
}

void *arch_stack_init(void *stack_top, void (*entry)(void (*fn)(void *), void *arg),
                      void (*fn)(void *), void *arg)
{
    uint64_t *frame = (uint64_t *)(((uintptr_t)stack_top & ~(uintptr_t)15) - F_WORDS * sizeof(uint64_t));
    memset(frame, 0, F_WORDS * sizeof(uint64_t));
    frame[F_X0] = (uint64_t)(uintptr_t)fn;
    frame[F_X1] = (uint64_t)(uintptr_t)arg;
    frame[F_ELR] = (uint64_t)(uintptr_t)entry;
    frame[F_SPSR] = 0x5;            /* EL1h, DAIF clear: interrupts are on when the task starts */
    uint64_t features;
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(features));
    if ((features >> 20) & 0xf) frame[F_SPSR] |= 1u << 22;      /* PAN stays on in every task (start.S) */
    return frame;
}

/* ID_AA64ISAR0_EL1.CRC32. It assumes that all cores are alike (hal.h). */
bool arch_has_crc32(void)
{
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    return (isar0 >> 16) & 0xf;
}

/* RNDR (ARMv8.5-RNG, s3_3_c2_c4_0): a 64-bit random number from the CPU's generator. ID_AA64ISAR0_EL1[63:60]
 * says whether it exists; the instruction sets the Z flag when no number was available. */
size_t arch_entropy(void *buf, size_t n)
{
    uint8_t *p = buf;
    uint64_t isar0, v, ok;
    size_t done = 0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    if (!(isar0 >> 60)) return 0;
    while (done < n) {
        int tries = 16;
        do {
            __asm__ volatile("mrs %0, s3_3_c2_c4_0\n\tcset %1, ne" : "=r"(v), "=r"(ok) : : "cc");
        } while (!ok && --tries);
        if (!ok) break;
        for (int k = 0; k < 8 && done < n; k++) p[done++] = (uint8_t)(v >> (8 * k));
    }
    return done;
}

/* The first gigabyte is mapped as device memory in the upper half (start.S); nothing above it can be mapped yet */
#define IO_BLOCK        0x200000ull                             /* one entry of l2_io_table */
#define IO_DESC_CACHED  (0x705ull | (3ull << 53))               /* AF, inner shareable, normal write-back, never executable */
extern uint64_t l2_io_table[512];                               /* start.S: 0-1 GB in 2 MB blocks */

/* The first gigabyte is mapped as device memory. IO_CACHED turns the 2 MB blocks of the range into
 * normal memory (break before make: the entry is invalid while the TLBs are flushed). The table is shared by
 * the kernel's and every process's address space, so the change is seen everywhere. */
extern uint64_t l2_table[512];                                  /* start.S: 1-2 GB, RAM, in 2 MB blocks */

/* [start, end), whole 2 MB blocks of the image that hold data only, become ordinary memory: writable and never
 * executable for the kernel (as start.S maps what follows _rx_end). Before the other cores touch any of it. */
void arch_mm_make_data(uintptr_t start, uintptr_t end)
{
    for (uint64_t a = start; a < end; a += IO_BLOCK) {
        uint64_t *e = &l2_table[(a - 0x40000000ull) / IO_BLOCK], want = a | 0x705 | (3ull << 53);
        irq_state_t f = arch_irq_save();
        *e = 0;
        __asm__ volatile("dsb ishst\n\ttlbi vaae1is, %0\n\tdsb ish\n\tisb" : : "r"(a >> 12) : "memory");
        *e = want;
        __asm__ volatile("dsb ishst\n\tisb" : : : "memory");
        arch_irq_restore(f);
    }
}

extern uint64_t l1_high[512];                                  /* start.S: TTBR1's table, empty at boot */

/* 1 GB blocks, read/write, never executable, as the identity map has RAM above 2 GB. New entries only: nothing
 * to invalidate, but the table walkers of every core must see them. */
void arch_map_high_ram(uint64_t end)
{
    if (end > KERNEL_HIGH_END) end = KERNEL_HIGH_END;
    for (uint64_t a = KERNEL_LOW_END; a < end; a += 1ull << 30) l1_high[a >> 30] = a | 0x705 | (3ull << 53);
    __asm__ volatile("dsb ishst\n\tisb" : : : "memory");
}

void *arch_map_io(uint64_t phys, size_t size, int cache)
{
    if (!phys || phys + size > 0x40000000ull || phys + size < phys) return NULL;
    if (cache != IO_CACHED) return phys_to_virt(phys);
    if (!size || (phys | size) & (IO_BLOCK - 1)) return NULL;
    for (uint64_t a = phys; a < phys + size; a += IO_BLOCK) {
        uint64_t want = a | IO_DESC_CACHED, *e = &l2_io_table[a / IO_BLOCK];
        irq_state_t f = arch_irq_save();
        if (*e != want) {
            *e = 0;
            uint64_t page = ((KERNEL_HIGH_BASE + a) >> 12) & 0xfffffffffffull;        /* VA[55:12] of the alias */
            __asm__ volatile("dsb ishst\n\ttlbi vaae1is, %0\n\tdsb ish\n\tisb" : : "r"(page) : "memory");
            *e = want;
            __asm__ volatile("dsb ishst\n\tisb" : : : "memory");
        }
        arch_irq_restore(f);
    }
    return phys_to_virt(phys);
}
