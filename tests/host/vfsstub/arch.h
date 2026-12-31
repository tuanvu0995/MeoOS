/* A CPU for kernel files that run on the build machine with the kernel's real headers (test_fsync_dir.c): one
 * core, no interrupts, and the running task is a variable. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef unsigned long irq_state_t;
static inline irq_state_t arch_irq_mask(void) { return 0; }
static inline void arch_irq_unmask(irq_state_t f) { (void)f; }
static inline void arch_irq_on(void) {}
static inline int  arch_irq_flags_on(irq_state_t f) { (void)f; return 0; }
static inline int  arch_irq_enabled(void) { return 0; }
struct task;
extern struct task *test_task;
static inline struct task *arch_current_task(void) { return test_task; }
static inline void arch_set_current_task(struct task *t) { test_task = t; }
static inline void arch_cpu_relax(void) {}
