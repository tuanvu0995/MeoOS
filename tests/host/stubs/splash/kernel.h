/* TEST STUB: what gui/splash.c uses of include/kernel.h, for tests/host/splash_test.c, which implements it */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define OWNER_KERNEL    (-1)
#undef PRIO_MAX                              /* <sys/resource.h> has one too */
#define PRIO_MAX        3
#define C3OS_VERSION    "test"
struct tty;
void *kmalloc_owner(size_t n, int owner);
void kfree(void *p);
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define ksnprintf snprintf
int  klog_read(char *out, int max);
int  task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty);
void task_sleep(uint32_t ms);
