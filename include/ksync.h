/* Queues, recursive mutexes and software timers on top of the scheduler's semaphores */
#pragma once
#include "kernel.h"

#define WAIT_FOREVER 0xFFFFFFFFu

/* Semaphore with three kinds of wait: 0 = do not wait, WAIT_FOREVER, or a timeout in ms */
bool sem_take(sem_t *s, uint32_t timeout_ms);

/* Fixed-size message queue */
struct kqueue;
struct kqueue *kq_create(uint32_t length, uint32_t item_size);
void     kq_delete(struct kqueue *q);
bool     kq_send(struct kqueue *q, const void *item, uint32_t timeout_ms, bool to_front);   /* ISR-safe with timeout 0 */
bool     kq_recv(struct kqueue *q, void *item, uint32_t timeout_ms);
uint32_t kq_count(struct kqueue *q);

/* Mutex that its owner may lock again. It must be initialized before the first lock, either where it is
 * defined (`static struct rmutex lock = RMUTEX_INIT;`, usable from boot) or with rmutex_init() before any
 * other task can reach it. An all-zero rmutex is a locked mutex without an owner: rmutex_lock() never returns. */
struct rmutex { sem_t sem; struct task *owner; int depth; uint32_t owner_serial; };
#define RMUTEX_INIT { .sem = { 1 } }
void rmutex_init(struct rmutex *m);
void rmutex_lock(struct rmutex *m);
/* As rmutex_lock(), giving up after about timeout_ms (in steps of 100 ms): false, and the mutex is not held. For
 * code that must go on when the holder is stuck, such as a shutdown. */
bool rmutex_lock_timeout(struct rmutex *m, uint32_t timeout_ms);
/* As rmutex_lock(), but never waits: false, and the mutex is not held, if another live task holds it. For a task
 * that many wait on, such as the timer task. */
bool rmutex_trylock(struct rmutex *m);
void rmutex_unlock(struct rmutex *m);

/* One-shot and periodic timers with microsecond arguments and millisecond resolution.
 * Callbacks run in the "timer" task. */
struct ktimer {
    void (*fn)(void *arg);
    void *arg;
    uint64_t expire;        /* platform_time_us() when it fires */
    uint64_t period;        /* 0 = one shot */
    bool active;
    struct ktimer *next;
};
void ktimer_init(void);
void ktimer_start(struct ktimer *t, uint64_t delay_us, bool periodic);
void ktimer_stop(struct ktimer *t);
