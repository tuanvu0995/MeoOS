/* The CPU's part of pietest.c (AArch64): its entry, its one kind of relocation, its thread-local storage */
#pragma once
#include "c3sys.h"

#define PIE_RELATIVE   1027             /* R_AARCH64_RELATIVE */
#define PIE_LOW        0x100000000ul    /* a position-independent program is loaded above this */
#define PIE_HWCAP      3u               /* AT_HWCAP: FP and SIMD */

__asm__(".section .text.entry,\"ax\"\n.global _start\n.type _start, %function\n"
        "_start:\n  mov x29, #0\n  mov x30, #0\n  mov x0, sp\n  b run\n.previous\n");

/* Variant 1: the block follows 16 bytes at the thread pointer. Gives where the initial image goes in `area`
 * and sets the thread pointer. */
static inline char *pie_tls(char *area, unsigned long size, unsigned long align)
{
    (void)size;
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(area));
    return area + (align > 16 ? align : 16);
}
