/* page.h - 4 KB page allocator for user processes and shared surfaces (proc/page.c).
 * Pages are reference counted: a page mapped into two address spaces, or into one address space and
 * used by the display server, is returned to the pool when the last user lets go of it. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define PAGE_SIZE  4096u
#define PAGE_SHIFT 12
/* Two floors of the page pool. A program of the user's is refused memory when only page_reserve_kb() is left: a
 * 128th of the pool, PROC_RESERVE_KB to PROC_RESERVE_MAX_KB. What is left is for the kernel and the programs of the
 * system, which are refused at PROC_RESERVE_KB, so that they still work beside a program that stopped just short. */
#define PROC_RESERVE_KB     4096
#define PROC_RESERVE_MAX_KB 65536
#define PAGE_ALIGN(x) (((x) + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1))
/* The kernel heap (kmalloc) where there is a pool (a platform may take more on a large machine); the pool gets the
 * rest of RAM. Nothing as large as the screen belongs in the heap (screen_alloc() below), so that its size does not
 * depend on the screen's. */
#define KERNEL_HEAP_BYTES (16u << 20)

void  page_init(void);                      /* from kmain, right after the heap: the boot screen already takes pages */
void *page_alloc(unsigned n);               /* n contiguous pages, zeroed, one reference each; NULL if none */
void *page_try_alloc(unsigned n);           /* the same from free pages only: a cache is not made to give any up */
bool  page_ref(void *p);                    /* one more user of this page; false: the page is free, not a pool page or has 65535 users */
void  page_free(void *p);                   /* one user less; the page is reused when nobody is left */
unsigned page_refs(const void *p);          /* its users now; 0: free or not a pool page */
void  page_free_n(void *p, unsigned n);     /* page_free for n contiguous pages */
int   page_is_pool(const void *p);          /* does the address belong to the pool? */
/* The system image's memory, once its programs are read from the disk (proc/sysimg.c): [start, end) joins the pool.
 * Only the range the linker names __sysimg_start to __sysimg_end, once, before the first process. */
bool  page_pool_add(void *start, void *end);      /* false: there is no pool */
bool  page_spare(void);                     /* is more than PROC_RESERVE_KB of the pool free? (the file cache) */
bool  page_above(uint32_t kb);              /* the same question with another floor */
uint32_t page_reserve_kb(void);             /* the floor of the user's programs: proc_spare() */
/* For the task that writes the file cache's dirty pages out: sleeps ms, or, with `watch`, until an allocation
 * leaves less free than the programs' reserve and what may be dirty together. At least PAGE_LOW_PAUSE_MS. */
#define PAGE_LOW_PAUSE_MS 100u
void  page_low_wait(bool watch, uint32_t ms);
void  page_stats(uint32_t *total_kb, uint32_t *free_kb);   /* free_kb includes what page_set_cache() marked and
                                                              nobody else holds: the pool gets it back */
/* A cache's pages (fs/pagecache.c): the cache holds one reference and marks the page, saying where it keeps the
 * pointer to it (slot); with that reference as the only one left, the page counts as free. page_uncache() ends the
 * mark, before the cache drops its reference. page_used(): a marked page was looked at, so it stays a round longer. */
void  page_set_cache(void *p, void **slot);
void  page_uncache(void *p);
void  page_used(void *p);
/* How the pool gets marked pages back when it runs short: evict() ends the mark of the page *slot points to, drops
 * the reference and forgets the pointer. Called with interrupts masked, from anything that allocates: it must not
 * sleep. */
void  page_set_reclaim(void (*evict)(void **slot));
uint32_t page_cached_kb(void);      /* the part of page_stats()'s free_kb that a cache holds */
/* A cache took (pages > 0) or gave back (< 0) pool pages for its pointers to cached pages. They go when the pages
 * they point to are evicted, so they count as free and cached like those: what the pool has free does not move with
 * the files that happen to be cached. */
void  page_cache_overhead(int pages);

/* A buffer as large as the screen (kernel/screenmem.c): zeroed, page aligned and physically contiguous, so a
 * display device can scan it out. It comes from the pool; where there is none (or no run of pages that long),
 * from the heap. NULL: no memory. */
void *screen_alloc(size_t bytes);
void  screen_free(void *p, size_t bytes);   /* p may be NULL; bytes as given to screen_alloc() */
