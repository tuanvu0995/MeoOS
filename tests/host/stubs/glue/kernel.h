/* TEST STUB: the few kernel declarations that drivers/intel/igd_c3os.c and drivers/video/bootfb.c use, so
 * that tests/host/glue_test.c can build the real glue files on the build machine. The test implements them.
 * It stands in for include/kernel.h and include/hal.h (this directory comes first on the include path);
 * include/pci.h, include/bootfb.h and include/display.h are the real ones. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

uint64_t virt_to_phys(const void *p);   /* include/hal.h */
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void task_sleep(uint32_t ms);
void platform_reboot(void) __attribute__((noreturn));      /* include/hal.h */
uint64_t platform_time_us(void);       /* include/hal.h */
void platform_delay_us(uint32_t us);
uint64_t platform_ram_top(void);
struct tty;
int  task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty);
typedef struct { volatile int count; } sem_t;
void sem_init(sem_t *s, int count);
bool sem_wait_timeout(sem_t *s, uint32_t ms);
void sem_post(sem_t *s);

enum { IO_UNCACHED, IO_WRITE_COMBINE };
void *arch_map_io(uint64_t phys, size_t size, int cache);
