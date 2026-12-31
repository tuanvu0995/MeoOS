/* Stand-in for include/kernel.h in the host test of net/sshd_auth.c. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int irq_state_t;
static inline irq_state_t arch_irq_save(void) { return 0; }
static inline void arch_irq_restore(irq_state_t f) { (void)f; }
static inline uint64_t platform_time_us(void) { return 0; }
#define ksnprintf snprintf
int kprintf(const char *fmt, ...);
bool parse_u32(const char *s, uint32_t *out);
static inline void *kmalloc(size_t n) { return malloc(n); }
static inline void kfree(void *p) { free(p); }
