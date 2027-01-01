/* mm.h - the address space of a user process (implemented per architecture: arch/arm64/mmu.c).
 *
 * User memory lives between USER_BASE and USER_TOP, and in the low window [USER_LOW_BASE, USER_LOW_END) where a
 * program linked at a fixed low address goes (proc/exec.c). The kernel is mapped in every address space
 * (kernel-only pages), so a system call needs no switch of page tables. The kernel never dereferences a
 * user pointer: it looks the page up (mm_lookup) and uses the page's own address, see proc/umem.c. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "page.h"
#include "arch.h"      /* USER_BASE (where programs are linked), USER_TOP, USER_LOW_BASE and USER_LOW_END */

/* May a process have memory in [start, end), or at va? */
static inline bool user_range(uint64_t start, uint64_t end)
{
    return (start >= USER_BASE && end <= USER_TOP) || (start >= USER_LOW_BASE && end <= USER_LOW_END);
}
static inline bool user_addr(uint64_t va) { return va < USER_TOP && user_range(va, va + 1); }


enum { MM_R = 1, MM_W = 2, MM_X = 4,
       MM_KEEP = 8,                     /* the page is not from the pool (system image): never freed */
       MM_SHARED = 16,                  /* a page of a shared object: freed with its last reference, not private */
       MM_NOWRITE = 32,                 /* of a range, not of a page: mprotect() may never make it writable */
       MM_CLEAN = 64,                   /* for mm_map(): the instruction caches see this page already */
       MM_NOEXEC = 128,                 /* of a range: mprotect() may never make it executable */
       MM_WC = 256,                     /* device memory, write combining; without MM_WC or MM_UC: write back */
       MM_UC = 512,                     /* device memory, not cached. mm_protect() keeps what a page has */
       MM_COW = 1024 };                 /* from mm_lookup(): a private page that another address space shares since
                                         * a fork; it stays read-only until mm_unshare() or a copy replaces it */

struct mm {
    uint64_t *l1;                       /* top-level table (one page) */
    uint8_t   asid;
    uint32_t  pages;                    /* user pages mapped right now */
    uint32_t  kept;                     /* of those, MM_KEEP and MM_SHARED: they need not end with the process */
    uint32_t  tables;                   /* page-table pages, including l1 */
};

/* With several cores: mm_unmap, mm_protect and mm_destroy return only after no core can use the old
 * translation any more (ARM64: broadcast TLB invalidation; an architecture without one uses
 * smp_tlb_shootdown(), include/smp.h). mm_create does the same for whatever the previous owner of its
 * ASID left behind. mm_destroy may be called only when no core has the address space loaded.
 * mm_switch runs on the core that switches, with interrupts masked. */
void  mm_init(void);    /* once, after page_init() and before the first address space */
int   mm_create(struct mm *mm);                                          /* empty, with an ASID of its own; 0 or -ENOMEM */
void  mm_destroy(struct mm *mm);                                        /* unmaps and frees everything */
int   mm_map(struct mm *mm, uint64_t va, void *page, int prot);         /* 0 or -ENOMEM; takes over one page reference */
void  mm_unmap(struct mm *mm, uint64_t va, unsigned npages);            /* drops the references */
void *mm_lookup(const struct mm *mm, uint64_t va, int *prot);           /* the page mapped at va (page aligned), or NULL */
/* Change R/W/X of a mapped page. Without MM_R (PROT_NONE) the page keeps its contents and stays counted, but the
 * program cannot touch it, and mm_lookup() reports no MM_R: the kernel must not use it for the program either. */
int   mm_protect(struct mm *mm, uint64_t va, int prot);
/* The same for every page mapped in [start, end). Like mm_unmap() it steps over absent tables, so its cost goes
 * with the memory in use, not with the size of the range: a range of many gigabytes may be reserved. */
void  mm_protect_range(struct mm *mm, uint64_t start, uint64_t end, int prot);
/* mm_protect() and mm_protect_range() never make an MM_COW page writable, nor a private page that has another
 * user: such a page becomes MM_COW instead, and the write that follows faults (proc/umem.c copies it). */
/* fork(): dst (just made by mm_create) gets every page of src. Pages of shared objects and pages that are not the
 * pool's are mapped as they are; a private page is shared and becomes MM_COW in both, or, when it has another user
 * already (pinned for a read the kernel is doing) or cannot have one more, dst gets a copy. Returns after no core
 * can write src's shared pages through an old translation. 0, or -ENOMEM: the caller mm_destroy()s dst, and src's
 * MM_COW pages copy themselves as they are written (or just get the right back, being alone). */
int   mm_fork(struct mm *dst, struct mm *src);
/* An MM_COW page that nobody else uses any more: make it private again with prot. 0, or -EFAULT: not mapped. */
int   mm_unshare(struct mm *mm, uint64_t va, int prot);
/* Code was written to this page (the kernel's address of it): make the instruction caches of all cores see it.
 * mm_map() and mm_protect() do it themselves for what they make executable. */
void  mm_sync_code(const void *page);
void  mm_sync_pages(void *const *pages, unsigned n);                    /* the same for several; NULLs are skipped */
/* Write back and drop every core's cached lines of this page (the kernel's address of it): before the page is
 * first mapped write combining or uncached, and before such a page is used as ordinary memory again */
void  mm_flush_dcache(const void *page);
#ifdef C3_TESTS
void  mm_test_teardown(void);           /* called by mm_destroy() half way, for a test to hold it there */
#endif
void  mm_switch(const struct mm *mm);                                   /* NULL: kernel-only address space */
