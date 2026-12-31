/* What the test programs do by hand in the CPU's own instructions (AArch64). They are built without FP code,
 * so registers are written and read with assembly. */
#pragma once
#include <stdint.h>
#include "c3sys.h"

#define KERNEL_ADDRESS 0x40200000ul      /* where the kernel's code is */

/* Two registers of the FP/SIMD state that no C code here touches */
static inline void fp_put(uint64_t v) { __asm__ volatile(".arch_extension fp\n\tfmov d8, %0\n\tfmov d31, %0" : : "r"(v)); }
static inline uint64_t fp_low(void)  { uint64_t v; __asm__ volatile(".arch_extension fp\n\tfmov %0, d8" : "=r"(v)); return v; }
static inline uint64_t fp_high(void) { uint64_t v; __asm__ volatile(".arch_extension fp\n\tfmov %0, d31" : "=r"(v)); return v; }

/* Does C3_set_tls load the thread pointer? The one before is put back. */
static inline int tls_loads(void)
{
    uint64_t old, tp = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(old));
    long set = SC1(C3_set_tls, 0x1234);
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    SC1(C3_set_tls, old);
    return set == 0 && tp == 0x1234;
}

static inline void test_set_tls(void *tp) { __asm__ volatile("msr tpidr_el0, %0" : : "r"(tp)); }

/* clone(); the new thread or child calls fn(arg) on the stack that ends at stack_top and then exits with what fn
 * left as its result (the call of a function that returns nothing included). The id or -errno. */
static inline long test_clone(long flags, void *stack_top, volatile int *ptid, volatile int *ctid, void *fn, void *arg)
{
    uint64_t *sp = (uint64_t *)((uintptr_t)stack_top & ~(uintptr_t)15) - 2;
    sp[0] = (uint64_t)(uintptr_t)fn;
    sp[1] = (uint64_t)(uintptr_t)arg;
    register long x8 __asm__("x8") = 220;
    register long x0 __asm__("x0") = flags;
    register long x1 __asm__("x1") = (long)sp;
    register long x2 __asm__("x2") = (long)ptid;
    register long x3 __asm__("x3") = 0;
    register long x4 __asm__("x4") = (long)ctid;
    __asm__ volatile("svc #0\n\t"
                     "cbnz x0, 1f\n\t"
                     "ldp x9, x0, [sp], #16\n\t"
                     "blr x9\n\t"
                     "mov x8, #93\n\t"
                     "svc #0\n"
                     "1:"
                     : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory", "x9", "x30");
    return x0;
}

/* clone() with the stack pointer exactly `sp`, which need not be aligned: the new thread stores the stack pointer
 * it was given in *seen and exits without using it (ARM64 faults on a misaligned one only when it is used). The id
 * or -errno. */
static inline long test_clone_at(long flags, uintptr_t sp, volatile int *tid, volatile uintptr_t *seen)
{
    register long x8 __asm__("x8") = 220;
    register long x0 __asm__("x0") = flags;
    register long x1 __asm__("x1") = (long)sp;
    register long x2 __asm__("x2") = (long)tid;
    register long x3 __asm__("x3") = 0;
    register long x4 __asm__("x4") = (long)tid;
    register long x5 __asm__("x5") = (long)seen;
    __asm__ volatile("svc #0\n\t"
                     "cbnz x0, 1f\n\t"
                     "mov x9, sp\n\t"
                     "str x9, [x5]\n\t"
                     "mov x8, #93\n\t"
                     "svc #0\n"
                     "1:"
                     : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "x9");
    return x0;
}

/* ---- signal tests ---- */
/* The machine context of the ucontext a handler is given: the pc, sp, and two registers that test_worker_loop()
 * holds its values in */
static inline uint64_t *uc_pc(void *uc)          { return (uint64_t *)((char *)uc + 176) + 33; }
static inline uint64_t  uc_sp(const void *uc)    { return ((const uint64_t *)((const char *)uc + 176))[32]; }
static inline uint64_t  uc_held(const void *uc, int k) { return ((const uint64_t *)((const char *)uc + 176))[1 + 19 + k]; }

/* Instructions of a known length that fault: a store to address 0, an illegal one */
#define FAULT_STORE_BYTES 4
static inline void test_store_null(void) { __asm__ volatile("str xzr, [%0]" : : "r"(0ul) : "memory"); }
#define ILLEGAL_BYTES 4
static inline void test_illegal(void) { __asm__ volatile(".inst 0x00000000"); }

/* What a signal handler does to the vector registers: the interrupted code must get its own back */
static inline void test_fp_trash(void)
{
    __asm__ volatile(".arch_extension simd\n movi v0.16b, #0xff\n movi v8.16b, #0xff\n movi v31.16b, #0xff");
}

/* kill(pid, sig) with known values in a register and a vector register; both as they are after it */
static inline long test_kill_keeping(long pid, long sig, uint64_t fp, uint64_t *reg_after, uint64_t *fp_after)
{
    __asm__ volatile(".arch_extension simd\n fmov d8, %0" : : "r"(fp));
    register long x8 __asm__("x8") = 129;
    register long x0 __asm__("x0") = pid;
    register long x1 __asm__("x1") = sig;
    register long x19 __asm__("x19") = 77;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x19) : "memory");
    __asm__ volatile(".arch_extension simd\n fmov %0, d8" : "=r"(*fp_after));
    *reg_after = (uint64_t)x19;
    return x0;
}

/* Holds `mine` in uc_held(0) and its complement in uc_held(1) until *leave */
static inline void test_worker_loop(volatile int *leave, uint64_t mine)
{
    __asm__ volatile("mov x19, %1\n mvn x20, %1\n"
                     "1: add x9, x9, #1\n ldr w10, [%0]\n cbz w10, 1b\n"
                     : : "r"(leave), "r"(mine) : "x9", "x10", "x19", "x20", "memory");
}

/* rt_sigreturn() with a made-up frame (frame: 800 zeroed words) that asks for the kernel's mode */
static inline void test_hostile_sigreturn(uint64_t *frame)
{
    uint64_t *machine = frame + (128 + 176) / 8;
    machine[32] = 0x40000000;                                   /* sp */
    machine[33] = 0x40080000;                                   /* pc */
    machine[34] = 0x3c5;                                        /* EL1h, everything masked */
    register long x8 __asm__("x8") = 139;
    register uint64_t *top __asm__("x9") = frame;
    __asm__ volatile("mov sp, x9\n svc #0" : : "r"(x8), "r"(top) : "memory");
}

/* Two words of code: "return n" (n below 256), for tests that write code and run it */
#define TEST_CODE0(n) (0x52800000u | ((uint32_t)(n) << 5))      /* mov w0, #n */
#define TEST_CODE1    0xd65f03c0u                               /* ret */

/* What a C library does to the CPU's caches in user mode, without a system call: see threadtest */
#define TEST_HAS_CACHE_OPS 1
static inline int test_cache_type_ok(void)
{
    uint64_t ctr, dczid;
    __asm__ volatile("mrs %0, ctr_el0\n\tmrs %1, dczid_el0" : "=r"(ctr), "=r"(dczid));
    return (ctr >> 16 & 0xf) && !(dczid & 0x10);
}
static inline void test_zero_block(void *p) { __asm__ volatile("dc zva, %0" : : "r"(p) : "memory"); }

/* The rounding mode: set toward zero (on) or back to the default, and read as 1 toward zero, 0 the default, -1
 * anything else. A new thread inherits it, and Linux on arm64 leaves it to a signal handler as it was. */
#define TEST_HANDLER_ROUNDING 1         /* what a handler sees when the interrupted code rounds toward zero */
static inline void test_round_to_zero(int on)
{
    __asm__ volatile("msr fpcr, %0" : : "r"(on ? 3ull << 22 : 0ull));
}
static inline int test_rounding(void)
{
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return (fpcr >> 22 & 3) == 3 ? 1 : (fpcr >> 22 & 3) ? -1 : 0;
}

/* Registers wider than those of fp_put(): none here */
static inline int  test_has_wide(void)            { return 0; }
static inline void test_wide_put(uint64_t v)      { (void)v; }
static inline int  test_wide_holds(uint64_t v)    { (void)v; return 1; }
static inline void test_wide_trash(void)          { }

#define TEST_USER_BASE 0x100000000ull   /* where programs are linked (arch/arm64/arch.h) */
