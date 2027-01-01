/* libvpx yields while it waits for another thread's row. For MeoOS only. */
#pragma once
#include "../../../sdk/include/c3thread.h"

static inline int sched_yield(void) { c3_yield(); return 0; }
