/* Stand-in for include/kernel.h for the host test of kernel/privacy.c: the kernel lock is a mutex and the
 * clock is one the test sets. The test defines the functions. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef uint64_t irq_state_t;
irq_state_t arch_irq_save(void);
void     arch_irq_restore(irq_state_t f);
uint64_t platform_time_us(void);
void     gui_wake(void) __attribute__((weak));
size_t   priv_test_strlcpy(char *d, const char *s, size_t n);
#define strlcpy priv_test_strlcpy       /* not every host C library has it */
