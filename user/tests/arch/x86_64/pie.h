/* The CPU's part of pietest.c (x86-64): its entry, its one kind of relocation, its thread-local storage */
#pragma once
#include "c3sys.h"

#define PIE_RELATIVE   8                /* R_X86_64_RELATIVE */
#define PIE_LOW        0x400000ul       /* a position-independent program is loaded above this */
#define PIE_HWCAP      (1u | 3u << 25)  /* AT_HWCAP (CPUID edx): FPU, SSE, SSE2 */

__asm__(".section .text.entry,\"ax\"\n.global _start\n.type _start, @function\n"
        "_start:\n  xorl %ebp, %ebp\n  movq %rsp, %rdi\n  andq $-16, %rsp\n  call run\n.previous\n");

/* Variant 2: the block ends at the thread pointer, which holds its own address. Gives where the initial image
 * goes in `area` and sets the thread pointer. */
static inline char *pie_tls(char *area, unsigned long size, unsigned long align)
{
    unsigned long bytes = (size + (align ? align : 1) - 1) & ~((align ? align : 1) - 1);
    char *tp = area + bytes;
    *(char **)tp = tp;
    c3_syscall(C3_set_tls, (long)tp, 0, 0, 0, 0, 0);
    return area;
}
