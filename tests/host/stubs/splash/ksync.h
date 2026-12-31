/* TEST STUB: see kernel.h in this directory. One thread: the lock does nothing. */
#pragma once
struct rmutex { int unused; };
#define RMUTEX_INIT { 0 }
static inline void rmutex_lock(struct rmutex *m) { (void)m; }
static inline void rmutex_unlock(struct rmutex *m) { (void)m; }
