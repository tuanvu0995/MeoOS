/* What the GPU memory code (ppgtt.c, render.c) needs from the machine, so that it runs against a mock on the
 * development computer (docs/intel-render-design.md). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RENDER_PAGE     4096u

struct proc;

/* Where the time of a program's submissions went, summed over a few seconds */
struct igd_submit_times {
    uint32_t jobs;
    uint64_t prepare_us;                                /* the lists of buffers and fences */
    uint64_t place_us;                                  /* the page tables */
    uint64_t deps_us;                                   /* the wait for other jobs' fences */
    uint64_t queue_us;                                  /* the wait for a turn and the locks, and the start */
    uint64_t run_us;                                    /* until the job was seen to be done */
    uint32_t longest_us;                                /* of one submission, all of it */
};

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
    uint64_t (*time_us)(void *ctx);                     /* NULL: submissions are not timed */
    void (*times)(void *ctx, bool composer, const struct igd_submit_times *t);      /* no lock held */
};
