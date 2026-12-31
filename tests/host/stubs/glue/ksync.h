/* Stand-in for include/ksync.h: the parts the Intel glue and render_guard.c use; the tests define the calls */
#pragma once

struct rmutex { int unused; };
#define RMUTEX_INIT { 0 }

void rmutex_lock(struct rmutex *m);
void rmutex_unlock(struct rmutex *m);

/* after kernel.h, which has sem_t */
bool sem_take(sem_t *s, uint32_t timeout_ms);
