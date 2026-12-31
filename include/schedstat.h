/* How long tasks wait for a core, how long the kernel lock is held, and a trace of what the scheduler and the
 * display server did (kernel/schedstat.c, docs/kernel/scheduler.md "Measuring"). Read in /proc/schedlat,
 * /proc/lockstat and /proc/trace.
 *   schedlat  always on: a counter reading when a task becomes ready, one histogram bucket when it gets a core
 *   lockstat  only in a build with LOCKSTAT=1 (CONFIG_LOCKSTAT): every kernel lock and unlock reads the clock
 *   trace     only in a build with TRACE=1 (CONFIG_TRACE): a ring of the last TRACE_EVENTS events */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SCHEDLAT_CLASSES 16         /* rows: the rank of the ready lists, 2 * (2 * priority + focus) + woke (kernel/sched.c) */
#define SCHEDLAT_BUCKETS 24         /* bucket b counts waits of 2^(b-1) to 2^b - 1 microseconds; the last, longer */

/* A task of this class waited `us` from ready to running on the calling core. Interrupts masked. */
void schedlat_count(unsigned cls, uint64_t us);
int  schedlat_proc(char *b, int max);
#define SCHEDLAT_PROC_SIZE (256 + SCHEDLAT_CLASSES * (64 + SCHEDLAT_BUCKETS * 11))

#ifdef CONFIG_LOCKSTAT
void lockstat_taken(void *from);    /* by kernel_lock() once it holds the lock: who took it */
void lockstat_released(void);       /* by kernel_unlock() before it lets go */
int  lockstat_proc(char *b, int max);
#define LOCKSTAT_PROC_SIZE 4096
#endif

/* ---- the trace ring ---- */
enum trace_kind {
    TR_SWITCH = 1,  /* a core switched to task a (from task b) */
    TR_WAKE,        /* task a became ready (b: the task that made it so) */
    TR_COMPOSE,     /* the display server begins a frame (a = 1) or ends it (a = 0) */
    TR_PRESENT,     /* an app presented window a (b: its serial, 0 for a plain present) */
    TR_FRAME,       /* the display server answered frame request b of window a */
    TR_INPUT,       /* the display server took an input event of type a */
};
#ifdef CONFIG_TRACE
#define TRACE_EVENTS 16384
void trace_event(unsigned kind, uint32_t a, uint32_t b);
int  trace_proc(char *b, int max);
#define TRACE_PROC_SIZE (TRACE_EVENTS * 40 + 64 * 64)
#else
static inline void trace_event(unsigned kind, uint32_t a, uint32_t b) { (void)kind; (void)a; (void)b; }
#endif
