/* The semaphores of libvpx's VP8 decoder, over a mutex and a condition variable. For MeoOS only. */
#pragma once
#include "../../../sdk/include/c3thread.h"

typedef struct { struct c3_mutex lock; struct c3_cond posted; unsigned count; } sem_t;

static inline int sem_init(sem_t *s, int shared, unsigned value)
{
    s->lock.state = 0;
    s->posted.sequence = 0;
    s->count = value;
    return 0;
}

static inline int sem_destroy(sem_t *s) { return 0; }

static inline int sem_wait(sem_t *s)
{
    c3_mutex_lock(&s->lock);
    while (!s->count) c3_cond_wait(&s->posted, &s->lock);
    s->count--;
    c3_mutex_unlock(&s->lock);
    return 0;
}

static inline int sem_post(sem_t *s)
{
    c3_mutex_lock(&s->lock);
    s->count++;
    c3_cond_signal(&s->posted);
    c3_mutex_unlock(&s->lock);
    return 0;
}
