/* The state behind include/igd_guard.h. The deadline is looked at from timer interrupts before they take the
 * kernel lock, and by cores that spin for that lock: it needs neither a working scheduler nor a free lock. */
#include "kernel.h"
#include "hal.h"
#include "igd_guard.h"

static volatile uint64_t soft_us, hard_us;      /* 0: not armed */
static volatile bool fixed, held, unsafe, lost;

static uint64_t in_ms(uint32_t ms) { return platform_time_us() + ms * 1000ull; }

void igd_guard_arm(void)
{
    soft_us = in_ms(IGD_GUARD_SOFT_MS);
    if (!fixed) hard_us = in_ms(IGD_GUARD_STUCK_MS);
}

void igd_guard_step(void)
{
    if (hard_us && !fixed) hard_us = in_ms(IGD_GUARD_STUCK_MS);
}

void igd_guard_last_resort(uint32_t ms)
{
    fixed = true;
    hard_us = in_ms(ms);
}

void igd_guard_disarm(void)
{
    soft_us = 0;
    if (!fixed) hard_us = 0;                    /* a last resort stays until the machine is reset */
}
bool igd_guard_late(void) { return soft_us && platform_time_us() >= soft_us; }
bool igd_guard_armed(void) { return hard_us != 0; }

/* A full reset of the machine, the GPU included (PLTRST#). Nothing is printed and nothing is asked of the GPU:
 * the caller may be the only core that still runs. The stick is idle, its writes are held. */
void igd_guard_tick(void)
{
    uint64_t end = hard_us;
    if (end && platform_time_us() >= end) platform_reboot();
}

void igd_guard_hold(bool on) { held = on; }
bool igd_guard_writes_held(void) { return held; }

void igd_guard_wait_writes(void)
{
    while (held) task_sleep(20);
}

void igd_guard_gpu_unsafe(bool u) { unsafe = u; }
void igd_guard_gpu_lost(void) { lost = true; }
bool igd_guard_kexec_refused(void) { return unsafe || lost; }
