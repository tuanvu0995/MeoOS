#include "kernel.h"
#include "disks.h"
#include "disk_service.h"
#include "vfs.h"
#include "reliab.h"
#include "proc.h"
#include "rtc.h"
#include "splash.h"
#include "page.h"

void kmain(void)
{
    platform_init();
    heap_init();
    page_init();                /* before the first buffer of screen size */
    sched_init();
    splash_start();             /* a picture from here on, where the screen needs no tasks */

    kprintf("\n\nMeoOS %s on %s/%s (build %s %s)\n", C3OS_VERSION, ARCH_NAME, platform_name, __DATE__, __TIME__);
    size_t total, used, big;
    uint32_t blocks;
    heap_stats(&total, &used, &big, &blocks);
    kprintf("[boot] cpu %u MHz, heap %u KB, tick %d Hz, max %d tasks\n", platform_cpu_mhz(),
            (unsigned)(total / 1024), TICK_HZ, MAX_TASKS);

    reliab_boot();
    rtc_boot();                 /* the time is known before any task runs, if the machine has a clock */
    vfs_init();
    disks_init();               /* the disks the drivers registered while the root was found */
    procs_init();
    splash_step(SPLASH_PROCESSES);
    platform_timer_start();
    task_mark_essential(task_create("init", init_task, NULL, 16384, 3, &console_tty));    /* pid 1 */
    procs_start();              /* its tasks come after init */
    disk_mounts_init();         /* after init too: a task made before it would take pid 1 */
    wdt_init();
    reaper_init();
    smp_init();
    kprintf("[boot] interrupts on, multitasking started\n");
    arch_irq_enable();

    /* task 0 becomes the idle task of this core: sleep until an interrupt (dead tasks: the reaper) */
    for (;;) {
        platform_idle_check();
        sched_idle();
    }
}
