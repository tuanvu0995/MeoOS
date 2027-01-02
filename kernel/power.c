/* Orderly shutdown and restart. Every way of switching the system off or restarting it on purpose comes here
 * (the reboot and poweroff commands, the power menu of the display server, the updater, the system call of
 * apps), so that what is in memory reaches the disk first. See docs/system/reliability.md ("Shutdown and restart"). */
#include "kernel.h"
#include "audio.h"
#include "hal.h"
#include "reliab.h"
#include "settings.h"
#include "vfs.h"
#include "proc.h"
#include "splash.h"
#include "win.h"

static volatile bool going;             /* set once by the first system_shutdown(), never cleared */

bool system_shutting_down(void)
{
    return __atomic_load_n(&going, __ATOMIC_SEQ_CST);
}

/* Sound has nothing to put away unless its driver says so (drivers/hda_stream.c) */
__attribute__((weak)) void audio_shutdown(void) { }

/* Without a display server there is nobody to ask (gui/ending.c has the real ones) */
__attribute__((weak)) bool win_end_needed(int skip) { (void)skip; return false; }
__attribute__((weak)) void win_end_all(bool restart, int skip) { (void)restart; (void)skip; }
__attribute__((weak)) bool win_end_request(int reason) { (void)reason; return false; }

static struct { bool restart, ask; int skip; void (*jump)(void); } plan;    /* written by the one caller that does the work */

static __attribute__((noreturn)) void power_off(void)
{
    bool restart = plan.restart;
    kprintf("[power] %s\n", plan.jump ? "handing over to a new kernel" : restart ? "restarting" : "shutting down");
    wdt_stretch(60000);                 /* the flushes may take a while on a slow or worn disk */
    if (plan.ask) win_end_all(restart, plan.skip);      /* apps save first, within a bounded time */
    splash_shutdown();                  /* then the desktop goes at once: what follows may take a while */
    audio_shutdown();                   /* removes the file of HDMI sound being tried (drivers/hda_guard.h) */
    settings_flush();                   /* a setting changed in the last moments is still only in memory */
    syslog_flush();                     /* the last lines of the kernel log */
    proc_writeback_all(0);              /* what programs wrote into files through memory; from the flag above on no
                                           program writes more that way (proc/umem.c) */
    wdt_stretch(60000);                 /* again: a large write-back must not use up the time of the flushes */
    vfs_shutdown();                     /* open files reach the disk; from here on no task gets into the filesystem */
    platform_log_flush();               /* the log file of a boot stick; refused after block_shutdown() */
    /* Nothing below writes to the disk: no log line, no file, no crash record.
     * block_shutdown() closes the block device for new writes, waits for the one in progress (writers that do not
     * go through the filesystem, such as the updater writing a system slot) and flushes. The machine is reset
     * even if it reports an error. */
    if (block_shutdown()) kprintf("[power] the disk did not confirm the last flush\n");
    task_to_boot_core();                /* the one that must do what follows: a new kernel starts on it */
    smp_stop_others();                  /* the reset is issued while one core runs. After vfs_shutdown(), and
                                           with interrupts on: docs/kernel/smp.md, "Stopping the other cores" */
    task_sleep(100);                    /* let the console print its last characters */
    bool parked = platform_cpus_park();
    if (!parked && !plan.jump) kprintf("[power] not every core stopped: going on\n");
    if (plan.jump && parked) plan.jump();
    if (plan.jump) {
        kprintf("[power] not every core stopped: restarting through the firmware instead\n");
        platform_restart();
    }
    if (restart) platform_restart();
    platform_poweroff();
}

static void power_task(void *arg)
{
    (void)arg;
    power_off();
}

/* True for one caller only: the one that carries the shutdown out. Atomic, so this holds on several cores. */
static bool claim(void)
{
    return !__atomic_exchange_n(&going, true, __ATOMIC_SEQ_CST);
}

static __attribute__((noreturn)) void carry_out(bool restart)
{
    int me = current_task->app ? current_task->app : current_task->id;      /* its own windows cannot answer */
    plan.restart = restart;
    plan.skip = me;
    plan.ask = win_end_needed(me);
    /* With windows to ask, a task of its own does the work: a closing window can take the caller with it (a
     * Terminal window and the shell that typed "reboot"), and a shutdown must not stop half way. */
    if (plan.ask && task_create("poweroff", power_task, NULL, 8192, 2, NULL) >= 0)
        for (;;) task_sleep(1000);
    plan.ask = false;
    power_off();
}

void system_shutdown_unless_started(bool restart)
{
    if (claim()) carry_out(restart);
}

void system_shutdown(bool restart)
{
    /* The first caller does the work. A later one (the power menu clicked while "reboot" runs, a second
     * processor) must neither do it a second time nor return to a caller that expects no return: it sleeps
     * until the machine goes down. */
    if (claim()) carry_out(restart);
    for (;;) task_sleep(1000);
}

void system_handover(void (*jump)(void))
{
    if (claim()) {
        plan.jump = jump;
        carry_out(true);
    }
    for (;;) task_sleep(1000);
}

void system_shutdown_request(bool restart)
{
    if (!win_end_request(restart ? WIN_CLOSE_RESTART : WIN_CLOSE_SHUTDOWN)) system_shutdown(restart);
}
