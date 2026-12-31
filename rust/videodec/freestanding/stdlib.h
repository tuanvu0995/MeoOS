/* The allocator and abort come from the program's C library (user/lib); the rest is small enough to be here. */
#pragma once
#include <stddef.h>

void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void *realloc(void *p, size_t size);
void free(void *p);
void abort(void) __attribute__((noreturn));

static inline int abs(int x)
{
    return x < 0 ? -x : x;
}

static inline long long llabs(long long x)
{
    return x < 0 ? -x : x;
}

/* libvpx reads its settings for tests from the environment. There are none. */
static inline char *getenv(const char *name)
{
    return NULL;
}

static inline long strtol(const char *text, char **end, int base)
{
    return 0;
}

/* Only used by libvpx when it decodes with several threads. */
static inline void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    abort();
}
