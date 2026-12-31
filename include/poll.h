/* poll.h - waiting for any of several objects (kernel/poll.c): ppoll(), and whatever else has to sleep until
 * one of several things happens.
 *
 * A wait is made of the calling task's own slot and needs no memory and no clean-up:
 *     poll_begin();
 *     for (;;) {
 *         for (each object) { poll_watch(key); look at its state; }
 *         if (something is ready || the time is up) break;
 *         poll_sleep(ms_left);
 *     }
 *     poll_end();
 * A key is any address that stands for an object; it is never dereferenced. Whoever changes an object's state
 * calls poll_notify(key) afterwards. Watch first, then look: that order is what makes no wake-up get lost.
 * Two keys may share a wake-up bit, so a waiter may wake for nothing: it looks again and sleeps on. */
#pragma once
#include <stdint.h>

/* lwIP's socket header has values of its own under these names; these are Linux's, as programs use them */
#undef POLLIN
#undef POLLPRI
#undef POLLOUT
#undef POLLERR
#undef POLLHUP
#undef POLLNVAL
#undef POLLRDHUP
#define POLLIN   0x001
#define POLLPRI  0x002
#define POLLOUT  0x004
#define POLLERR  0x008          /* reported without being asked for, as are POLLHUP and POLLNVAL */
#define POLLHUP  0x010
#define POLLNVAL 0x020
#define POLLRDHUP 0x2000        /* the other end of a stream sends no more */

void poll_begin(void);
void poll_watch(const void *key);
void poll_sleep(uint32_t ms);           /* until a watched key is notified, or ms have passed (0: no limit) */
void poll_sleep_until(uint64_t until_us);  /* as poll_sleep(), until platform_time_us() reaches until_us (0: no limit) */
void poll_end(void);
void poll_wake(int task);                /* end that task's poll_sleep(): a signal for it */
void poll_notify(const void *key);      /* from any task or interrupt handler; never sleeps or allocates */
#ifdef C3_TESTS
int  poll_test_bits(int task);          /* how many wake-up bits the slot of that task watches (proc/poll_test.c) */
#endif

/* For edge-triggered waiting (epoll). Between poll_begin() and poll_end(): which bits the poll_watch() calls
 * since poll_watch_mark() stand for, and a number that changes with every notification of one of them. Read the
 * number before the state. */
void     poll_watch_mark(void);
uint64_t poll_watch_since(void);
uint32_t poll_edges(uint64_t bits);

struct proc;
void epoll_forget(struct proc *p, int fd);  /* proc/epoll.c: descriptor fd of p is closed or replaced */
