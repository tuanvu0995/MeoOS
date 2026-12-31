/* Stand-ins for the kernel headers that kernel/disk_mount.c needs, for tests/host/diskmount_test.c. The other
 * headers of this directory only include this one, but for senfs.h. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define OWNER_KERNEL (-1)
#define PROC_KSTACK  16384
#define kprintf      printf
void *kmalloc_owner(size_t n, int owner);
void  kfree(void *p);
#define strlcpy disk_test_strlcpy
size_t disk_test_strlcpy(char *d, const char *s, size_t n);

typedef struct { volatile int count; } sem_t;
struct tty;
void sem_init(sem_t *s, int count);
void sem_wait(sem_t *s);
bool sem_wait_timeout(sem_t *s, uint32_t ms);
void sem_post(sem_t *s);
int  task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty);

struct rmutex { int depth; };
#define RMUTEX_INIT { 0 }
void rmutex_lock(struct rmutex *m);
void rmutex_unlock(struct rmutex *m);
