/* Watchdog supervisor.
 * The hardware watchdog is fed ONLY by "wdtd", a task of priority 1 (the lowest above idle). So a
 * feed proves two things: the timer wakes sleepers (the task sleeps between feeds) and the scheduler
 * still gives low-priority tasks CPU time. A high-priority task that spins forever, a deadlock of the
 * scheduler or a stuck interrupt storm starves it, and the chip resets after C3OS_WDT_TIMEOUT_MS.
 * The watchdog is armed when wdtd first runs, i.e. after the long boot work (flash format, radio
 * calibration) that happens before the other tasks go idle. */
#include "kernel.h"
#include "reliab.h"

#define WDT_PERIOD_MS 1000

static volatile bool armed;
static volatile int stretch_depth;
static volatile uint32_t feeds;

void wdt_stretch(uint32_t max_ms)
{
    irq_state_t f = arch_irq_save();
    if (armed) {
        if (stretch_depth++ == 0 || max_ms > 0) platform_watchdog_start(max_ms ? max_ms : C3OS_WDT_TIMEOUT_MS);
    }
    arch_irq_restore(f);
}

void wdt_stretch_end(void)
{
    irq_state_t f = arch_irq_save();
    if (armed && stretch_depth > 0 && --stretch_depth == 0) platform_watchdog_start(C3OS_WDT_TIMEOUT_MS);
    arch_irq_restore(f);
}

static void wdtd(void *arg)
{
    if (C3OS_WDT_DISABLE) {
        kprintf("[wdt] hardware watchdog switched off in this build (C3OS_WDT_DISABLE)\n");
    } else if (!platform_watchdog_present()) {
        kprintf("[wdt] no hardware watchdog on this machine: a hung system is not reset\n");
    } else {
        platform_watchdog_start(C3OS_WDT_TIMEOUT_MS);
        armed = true;
        kprintf("[wdt] hardware watchdog armed, timeout %u ms\n", (unsigned)C3OS_WDT_TIMEOUT_MS);
    }
    for (;;) {
        task_sleep(WDT_PERIOD_MS);
        if (!armed || stretch_depth) continue;
        platform_watchdog_feed();
        feeds++;
    }
}

void wdt_init(void)
{
    task_mark_essential(task_create("wdtd", wdtd, NULL, 1536, 1, NULL));
}

int reliab_proc_watchdog(char *b, int max)
{
    return ksnprintf(b, max, "armed: %d\ntimeout_ms: %u\nfeeds: %u\nstretched: %d\n",
                     armed ? 1 : 0, (unsigned)C3OS_WDT_TIMEOUT_MS, (unsigned)feeds, stretch_depth);
}
