/* The parts of include/igd_guard.h that need the rest of the kernel. tests/host/render_guard_test.c stands in
 * for them. Nothing here touches the GPU. */
#include "kernel.h"
#include "hal.h"
#include "smp.h"
#include "vfs.h"
#include "proc.h"
#include "reliab.h"
#include "settings.h"
#include "display.h"
#include "usb/usb.h"
#include "notify.h"
#include "igd_guard.h"
#include "soc.h"

#define SETTLE_MS 2000          /* for the stick to finish what it was given */

/* What is on the way to the stick gets there, the kernel log last. Nothing is held. */
bool igd_guard_flush(void)
{
    settings_flush();
    syslog_flush();
    proc_writeback_all(0);
    if (vfs_sync()) return false;
    platform_log_flush();
    return true;
}

/* After the flush KERNEL.LOG stops at this point until igd_guard_release(). */
bool igd_guard_quiesce(void)
{
    if (!igd_guard_flush()) return false;
    /* Every write is made under the USB lock and looks at the flag there: with the lock taken once after
     * setting it, none is on its way and none starts */
    usb_lock();
    igd_guard_hold(true);
    usb_unlock();
    task_sleep(SETTLE_MS);
    return true;
}

void igd_guard_release(void) { igd_guard_hold(false); }

bool igd_guard_caller_is_root(void) { return current_task && current_task->uid == 0; }

/* An idle core turns its tick off (the first one sleeps until its next sleeper is due). An interrupt makes each
 * turn it on again, and platform_cpu_tick() and platform_timer_sleep() leave it on while the deadline is armed. */
void igd_guard_watch(void)
{
    irq_state_t f = arch_irq_save();
    for (int i = 0; i < MAX_CPUS; i++)
        if (cpus[i].started && i != this_cpu()->id) platform_ipi(i);
    arch_irq_restore(f);
}

void igd_guard_screen(bool show)
{
    if (show) bootcon_take();
    else platform_screen_take();
}

void igd_guard_restart(void) { system_shutdown(true); }

void igd_guard_notify(const char *title, const char *body)
{
    struct notify_req r = { .app = "system", .system = true, .kind = NOTIFY_ERROR, .flags = NOTIFY_F_STICKY,
                            .title = title, .body = body };
    if (notify_post_ex(&r, NULL) != NOTIFY_OK) notify_system_kind(NOTIFY_ERROR, title, body);
}
