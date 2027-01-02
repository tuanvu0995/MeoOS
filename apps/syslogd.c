/* syslogd: writes the kernel log to /var/log/messages (see kernel/syslog.c and docs/system/reliability.md).
 * It is a built-in SERVICE(), so it also runs on boards whose /etc/inittab was written by an older
 * version: init adds every SERVICE() app by itself.
 *   logread                  print the old and the current log   (tail -n 50 /var/log/messages: the latest lines)
 *   service stop syslogd     stop writing;  service disable syslogd: do not start at boot */
#include "c3os.h"
#include "reliab.h"

#ifndef SYSLOG_FLUSH_MS
#define SYSLOG_FLUSH_MS 45000u          /* a line waits at most this long in RAM */
#endif
#ifndef SYSLOG_BATCH_BYTES
#define SYSLOG_BATCH_BYTES 1536u        /* ...or until this much has accumulated */
#endif
#ifndef SYSLOG_FIRST_MS
#define SYSLOG_FIRST_MS 5000u           /* the first write after boot comes early: it holds the boot messages */
#endif

SERVICE(syslogd, "writes the kernel log to /var/log/messages")
{
    uint32_t deadline = 0;
    bool first = true;
    for (;;) {
        sleep_ms(1000);
        uint32_t pending = syslog_pending(), now = millis();
        if (!pending && !syslog_flush_requested()) { deadline = 0; continue; }
        if (!deadline) deadline = now + (first ? SYSLOG_FIRST_MS : SYSLOG_FLUSH_MS);
        if (syslog_flush_requested() || pending >= SYSLOG_BATCH_BYTES || (int32_t)(now - deadline) >= 0) {
            syslog_flush();
            deadline = 0;
            first = false;
        }
    }
    return 0;
}

static void dump(const char *path)
{
    char *buf = kmalloc(256);
    int fd = vfs_open(path, VO_READ), n;
    if (buf && fd >= 0)
        while ((n = vfs_read(fd, buf, 256)) > 0) current_task->tty->write(current_task->tty, buf, n);
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
}

APP(logread, "", "print the saved kernel log (/var/log/messages.0, then /var/log/messages)")
{
    syslog_flush();                     /* include what is still waiting in RAM */
    dump("/var/log/messages.0");
    dump("/var/log/messages");
    return 0;
}

/* Deliberate faults for testing the crash record, the reset and the watchdog */
static void spin(void *arg)
{
    for (;;) { }                        /* interrupts stay on: only the tasks below its priority starve */
}

APP_DEFINE(kpanic, "now | spin", "root: fault the KERNEL on purpose (crash record + reset), or hang the system with a spinning task", CMD_ROOT, 0)
{
    if (argc == 2 && !strcmp(argv[1], "spin")) {
        printf("kpanic: starting a priority-9 task that never yields; the watchdog must reset the system\n");
        sleep_ms(200);
        thread_start_ex("spinner", spin, NULL, 512, 9);
        sleep_ms(1000);
        return 0;
    }
    if (argc != 2 || strcmp(argv[1], "now")) return USAGE;
    printf("kpanic: faulting the kernel now\n");
    sleep_ms(200);
    kpanic_arm();
    __builtin_trap();               /* an illegal instruction on every architecture */
    return 0;
}
