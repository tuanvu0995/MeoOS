/* For gpu_queue_test: what proc/gpu_queue.c uses of the kernel, on one thread. The test is the scheduler: a sem_wait()
 * that would sleep runs the queue's next job, and task_create() starts nothing. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "c3os_syscall.h"

typedef struct { int count; } sem_t;
struct rmutex { int depth; };
#define RMUTEX_INIT { 0 }
void sem_init(sem_t *s, int count);
void sem_post(sem_t *s);
void sem_wait(sem_t *s);
bool sem_wait_timeout(sem_t *s, uint32_t ms);
bool sem_take(sem_t *s, uint32_t ms);
void rmutex_lock(struct rmutex *m);
void rmutex_unlock(struct rmutex *m);
int  task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack, int priority, void *out);
void task_sleep(uint32_t ms);
void task_nokill_enter(void);
void task_nokill_leave(void);
uint64_t platform_time_us(void);
