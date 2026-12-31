/* Stand-ins for the kernel headers that fs/pagecache.c needs, for tests/host/test_writeback.c. The other headers
 * of this directory only include this one. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define OWNER_KERNEL (-1)
#define kprintf      printf
typedef int irq_state_t;
static inline irq_state_t arch_irq_save(void) { return 0; }
static inline void arch_irq_restore(irq_state_t s) {}

void *kmalloc_owner(size_t n, int owner);
void *kmalloc(size_t n);
void  kfree(void *p);
void  heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks);
uint64_t platform_ram_bytes(void);

struct blockdev;
struct task { void *proc; };
extern struct task *current_task;

/* proc.h */
struct proc { char app_id[32]; bool confined; };
static inline bool proc_confined(const struct proc *p) { return p && p->confined; }

/* mm.h */
static inline void mm_sync_code(const void *page) {}
static inline void mm_sync_pages(void *const *pages, unsigned n) {}

/* pathbuf.h */
#define PATH_BUF(name) char name##_room[128], *name = name##_room
