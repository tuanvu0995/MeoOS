/* What the GPU memory code (ppgtt.c, render.c) needs from the machine, so that it runs against a mock on the
 * development computer (docs/intel-render-design.md). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define RENDER_PAGE     4096u

struct proc;

struct igd_mem {
    void *ctx;
    uint64_t ram;                                       /* bytes of RAM in the machine */
    void *(*page)(void *ctx);                           /* one zeroed 4 KB page the GPU can be given, or NULL */
    void (*page_free)(void *ctx, void *page);
    uint64_t (*phys)(void *ctx, const void *page);      /* its address for the GPU */
    void (*flush)(void *ctx, const void *at, size_t n); /* page table words just written reach the GPU */
    /* the GPU forgets every translation it has cached of the address space whose top table is at 'pml4' */
    void (*invalidate)(void *ctx, uint64_t pml4);
    void *(*alloc)(void *ctx, size_t n);                /* kernel memory the GPU does not see, or NULL */
    void (*free)(void *ctx, void *p);
    void (*lock)(void *ctx);                            /* one lock of the render driver */
    void (*unlock)(void *ctx);
    /* memory of the program that made the ioctl: 0 or an error */
    int (*from_user)(struct proc *p, void *dst, uint64_t uaddr, size_t n);
    int (*to_user)(struct proc *p, uint64_t uaddr, const void *src, size_t n);
    uint32_t (*owner)(void *ctx);                       /* the program that asks; NULL: there is only one */
};
