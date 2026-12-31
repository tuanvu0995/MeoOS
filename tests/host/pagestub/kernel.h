/* Stand-ins for the kernel headers that proc/page.c needs, for tests/host/page_test.c */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef int irq_state_t;
extern int masked;                          /* sections entered and not left */
static inline irq_state_t arch_irq_save(void) { return masked++; }
static inline void arch_irq_restore(irq_state_t f) { masked = f; }
typedef struct { int count; } sem_t;
extern int posted, slept_ms;               /* what page_low_wait() and the allocator did */
extern void (*while_waiting)(void);        /* runs inside the wait */
static inline void sem_post(sem_t *s) { s->count++; posted++; }
static inline void task_sleep(uint32_t ms) { slept_ms += (int)ms; }
static inline bool sem_wait_timeout(sem_t *s, uint32_t ms)
{
    if (while_waiting) while_waiting();
    if (!s->count) return false;
    s->count--;
    return true;
}
void kprintf(const char *fmt, ...);
void crash_save(uint32_t cause, uint64_t pc, uint64_t lr, uint64_t sp, uint64_t addr);
void fault_kernel(void) __attribute__((noreturn));
bool platform_ram_pool(unsigned n, uintptr_t *base, uintptr_t *end);
