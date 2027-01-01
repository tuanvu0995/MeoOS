/*
 * The part of POSIX threads that dav1d and libvpx use, over the threads of the C library (include/c3thread.h).
 * For MeoOS only: host builds take the system's <pthread.h>.
 */
#pragma once
#include <errno.h>
#include <stddef.h>
#include "../../../sdk/include/c3thread.h"

typedef struct c3_thread *pthread_t;
typedef struct { size_t stack; } pthread_attr_t;
typedef struct c3_mutex pthread_mutex_t;
typedef struct c3_cond pthread_cond_t;
typedef struct c3_once pthread_once_t;
typedef int pthread_mutexattr_t, pthread_condattr_t;
#define PTHREAD_ONCE_INIT {0}
#define PTHREAD_MUTEX_INITIALIZER {0}

static inline int pthread_attr_init(pthread_attr_t *a) { a->stack = 0; return 0; }
static inline int pthread_attr_destroy(pthread_attr_t *a) { return 0; }
static inline int pthread_attr_setstacksize(pthread_attr_t *a, size_t size) { a->stack = size; return 0; }

static inline int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*run)(void *), void *arg)
{
    return -c3_thread_create(t, run, arg, a ? a->stack : 0);
}

static inline int pthread_join(pthread_t t, void **result)
{
    void *r = c3_thread_join(t);
    if (result) *result = r;
    return 0;
}

static inline int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) { m->state = 0; return 0; }
static inline int pthread_mutex_destroy(pthread_mutex_t *m) { return 0; }
static inline int pthread_mutex_lock(pthread_mutex_t *m) { c3_mutex_lock(m); return 0; }
static inline int pthread_mutex_trylock(pthread_mutex_t *m) { return c3_mutex_trylock(m) ? 0 : EBUSY; }
static inline int pthread_mutex_unlock(pthread_mutex_t *m) { c3_mutex_unlock(m); return 0; }

static inline int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) { c->sequence = 0; return 0; }
static inline int pthread_cond_destroy(pthread_cond_t *c) { return 0; }
static inline int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { c3_cond_wait(c, m); return 0; }
static inline int pthread_cond_signal(pthread_cond_t *c) { c3_cond_signal(c); return 0; }
static inline int pthread_cond_broadcast(pthread_cond_t *c) { c3_cond_broadcast(c); return 0; }

static inline int pthread_once(pthread_once_t *once, void (*run)(void))
{
    c3_once(once, run);
    return 0;
}
