/* What the test programs do by hand in the CPU's own instructions (x86-64). They are built without FP code,
 * so registers are written and read with assembly. */
#pragma once
#include <stdint.h>
#include "c3sys.h"

#define KERNEL_ADDRESS 0xffffffff80000000ul      /* where the kernel's code is */

/* Two SSE registers that no C code here touches */
static inline void fp_put(uint64_t v) { __asm__ volatile("movq %0, %%xmm8\n\tmovq %0, %%xmm15" : : "r"(v)); }
static inline uint64_t fp_low(void)  { uint64_t v; __asm__ volatile("movq %%xmm8, %0" : "=r"(v)); return v; }
static inline uint64_t fp_high(void) { uint64_t v; __asm__ volatile("movq %%xmm15, %0" : "=r"(v)); return v; }

/* Does C3_set_tls load the thread pointer? (C code here uses no thread-local storage: FS base is free.) */
static inline int tls_loads(void)
{
    static uint64_t cell = 0x1234;
    uint64_t seen = 0;
    long set = SC1(C3_set_tls, &cell);
    if (!set) __asm__ volatile("movq %%fs:0, %0" : "=r"(seen));
    SC1(C3_set_tls, 0);
    return set == 0 && seen == 0x1234;
}

static inline void test_set_tls(void *tp) { SC1(C3_set_tls, tp); }

/* clone(); the new thread or child calls fn(arg) on the stack that ends at stack_top and then exits with what fn
 * left as its result (the call of a function that returns nothing included). The id or -errno. */
static inline long test_clone(long flags, void *stack_top, volatile int *ptid, volatile int *ctid, void *fn, void *arg)
{
    uint64_t *sp = (uint64_t *)((uintptr_t)stack_top & ~(uintptr_t)15) - 2;
    sp[0] = (uint64_t)(uintptr_t)fn;
    sp[1] = (uint64_t)(uintptr_t)arg;
    register long r10 __asm__("r10") = (long)ctid;              /* x86-64: the child's id before the thread pointer */
    register long r8 __asm__("r8") = 0;
    long ret;
    __asm__ volatile("syscall\n\t"
                     "testq %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "popq %%rax\n\t"
                     "popq %%rdi\n\t"
                     "callq *%%rax\n\t"
                     "movq %%rax, %%rdi\n\t"
                     "movl $60, %%eax\n\t"
                     "syscall\n"
                     "1:"
                     : "=a"(ret) : "a"(56l), "D"(flags), "S"(sp), "d"(ptid), "r"(r10), "r"(r8) : "rcx", "r11", "memory");
    return ret;
}

/* clone() with the stack pointer exactly `sp`, which need not be aligned: the new thread stores the stack pointer
 * it was given in *seen and exits without using it. The id or -errno. */
static inline long test_clone_at(long flags, uintptr_t sp, volatile int *tid, volatile uintptr_t *seen)
{
    register long r10 __asm__("r10") = (long)tid;               /* the child's id, then the thread pointer */
    register long r8 __asm__("r8") = 0;
    register long r12 __asm__("r12") = (long)seen;
    long ret;
    __asm__ volatile("syscall\n\t"
                     "testq %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "movq %%rsp, (%%r12)\n\t"
                     "xorl %%edi, %%edi\n\t"
                     "movl $60, %%eax\n\t"
                     "syscall\n"
                     "1:"
                     : "=a"(ret) : "a"(56l), "D"(flags), "S"(sp), "d"(tid), "r"(r10), "r"(r8), "r"(r12)
                     : "rcx", "r11", "memory");
    return ret;
}

/* ---- signal tests ---- */
/* The machine context of the ucontext a handler is given: the pc, sp, and two registers that test_worker_loop()
 * holds its values in. Its registers follow the 40 bytes of the ucontext's head: r8..r15, rdi, rsi, rbp, rbx,
 * rdx, rax, rcx, rsp, rip, eflags. */
static inline uint64_t *uc_pc(void *uc)          { return (uint64_t *)((char *)uc + 40) + 16; }
static inline uint64_t  uc_sp(const void *uc)    { return ((const uint64_t *)((const char *)uc + 40))[15]; }
static inline uint64_t  uc_held(const void *uc, int k) { return ((const uint64_t *)((const char *)uc + 40))[4 + k]; }

/* Instructions of a known length that fault: a store to address 0, an illegal one */
#define FAULT_STORE_BYTES 7
static inline void test_store_null(void) { __asm__ volatile("movq $0, (%%rax)" : : "a"(0ul) : "memory"); }
#define ILLEGAL_BYTES 2
static inline void test_illegal(void) { __asm__ volatile("ud2"); }

/* What a signal handler does to the vector registers: the interrupted code must get its own back */
static inline void test_fp_trash(void)
{
    __asm__ volatile("pcmpeqd %xmm0, %xmm0\n\tpcmpeqd %xmm8, %xmm8\n\tpcmpeqd %xmm15, %xmm15");
}

/* The rounding mode of both floating point units: set toward zero (on) or back to the default, and read as 1
 * toward zero, 0 the default, -1 anything else. A new thread inherits it; Linux starts a signal handler with the
 * default. */
#define TEST_HANDLER_ROUNDING 0         /* what a handler sees when the interrupted code rounds toward zero */
static inline void test_round_to_zero(int on)
{
    uint32_t sse = on ? 0x7f80 : 0x1f80;
    uint16_t x87 = on ? 0x0f7f : 0x037f;
    __asm__ volatile("ldmxcsr %0\n\tfldcw %1" : : "m"(sse), "m"(x87));
}
static inline int test_rounding(void)
{
    uint32_t sse;
    uint16_t x87;
    __asm__ volatile("stmxcsr %0\n\tfnstcw %1" : "=m"(sse), "=m"(x87));
    if ((sse & 0x6000) == 0x6000 && (x87 & 0x0c00) == 0x0c00) return 1;
    return !(sse & 0x6000) && !(x87 & 0x0c00) ? 0 : -1;
}

/* The 256-bit registers of AVX, where the CPU has them and the kernel keeps them: CPUID and XCR0 */
static inline int test_has_wide(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 27)) || !(c & (1u << 28))) return 0;       /* OSXSAVE, AVX */
    __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    return (a & 6) == 6;
}
/* v in all four quarters of ymm7, which no C code here touches; and are they all still there? */
static inline void test_wide_put(uint64_t v)
{
    __asm__ volatile("vmovq %0, %%xmm7\n\tvpunpcklqdq %%xmm7, %%xmm7, %%xmm7\n\t"
                     "vinsertf128 $1, %%xmm7, %%ymm7, %%ymm7" : : "r"(v));
}
static inline int test_wide_holds(uint64_t v)
{
    uint64_t q[4] = { 0, 0, 0, 0 };
    __asm__ volatile("vmovdqu %%ymm7, %0" : "=m"(q));
    return q[0] == v && q[1] == v && q[2] == v && q[3] == v;
}
static inline void test_wide_trash(void) { __asm__ volatile("vzeroall"); }

/* kill(pid, sig) with known values in a register and a vector register; both as they are after it */
static inline long test_kill_keeping(long pid, long sig, uint64_t fp, uint64_t *reg_after, uint64_t *fp_after)
{
    register long r15 __asm__("r15") = 77;
    long ret;
    __asm__ volatile("movq %0, %%xmm8" : : "r"(fp));
    __asm__ volatile("syscall" : "=a"(ret), "+r"(r15) : "a"(62l), "D"(pid), "S"(sig) : "rcx", "r11", "memory");
    __asm__ volatile("movq %%xmm8, %0" : "=r"(*fp_after));
    *reg_after = (uint64_t)r15;
    return ret;
}

/* Holds `mine` in uc_held(0) and its complement in uc_held(1) until *leave */
static inline void test_worker_loop(volatile int *leave, uint64_t mine)
{
    __asm__ volatile("movq %1, %%r12\n\tmovq %1, %%r13\n\tnotq %%r13\n"
                     "1: cmpl $0, (%0)\n\tje 1b"
                     : : "r"(leave), "r"(mine) : "r12", "r13", "cc", "memory");
}

/* rt_sigreturn() with a made-up frame (frame: 800 zeroed words) that asks for the kernel's code: rip and rsp in
 * the kernel, every flag. The kernel takes the frame to start 8 bytes below the stack pointer of the call. */
static inline void test_hostile_sigreturn(uint64_t *frame)
{
    uint64_t *regs = frame + 6;                                 /* struct rt_sigframe: uc_mcontext */
    regs[15] = KERNEL_ADDRESS;                                  /* rsp */
    regs[16] = KERNEL_ADDRESS;                                  /* rip */
    regs[17] = ~0ull;                                           /* eflags */
    __asm__ volatile("movq %0, %%rsp\n\tsyscall" : : "r"(frame + 1), "a"(15l) : "rcx", "r11", "memory");
}

/* Two words of code: "return n" (n below 256), for tests that write code and run it */
#define TEST_CODE0(n) (0xb8u | ((uint32_t)(n) << 8))            /* mov $n, %eax ... */
#define TEST_CODE1    0x9090c300u                               /* ... its last byte; ret; two nops */

/* x86-64 needs no cache maintenance for code, and has no instruction of that kind to check */
#define TEST_HAS_CACHE_OPS 0
static inline int test_cache_type_ok(void) { return 1; }
static inline void test_zero_block(void *p) { (void)p; }

#define TEST_USER_BASE 0x400000ull      /* where programs are linked (arch/x86_64/arch.h) */
