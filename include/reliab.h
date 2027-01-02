/* Reliability: hardware watchdog supervisor, crash record, persistent kernel log. See docs/system/reliability.md */
#pragma once
#include "kernel.h"

/* ---- build-time settings (override with -D on the compiler command line) ---- */
#ifndef C3OS_WDT_TIMEOUT_MS
#define C3OS_WDT_TIMEOUT_MS 20000       /* hardware watchdog timeout; the supervisor feeds it once a second */
#endif
#ifndef C3OS_WDT_DISABLE
#define C3OS_WDT_DISABLE 0              /* 1: never start the watchdog (debugging with a debugger attached) */
#endif
/* C3OS_FAULT_HALT: define it to halt (watchdog stopped) after a fault in the kernel instead of resetting */

/* ---- reset reason and crash record (kernel/crashrec.c) ---- */
struct crash_rec {
    uint32_t  magic, cause;
    /* Register width of the CPU. link: where the faulting code would return to or how to find it (ARM64 the
     * link register, amd64 the frame pointer); addr: the address whose access faulted (FAR, CR2) or 0. */
    uintptr_t pc, link, sp, addr;
    uint32_t  uptime_ms, task_id, flags;
    char      task[16];
    uint32_t  sum;
};
#define CRASH_KERNEL 1                  /* flags: the kernel itself faulted (the system was reset) */
void reliab_boot(void);                 /* once, early in kmain: report reset reason and previous crash */
bool fault_is_kernel(void);             /* would a fault right now take the whole system down? */
void crash_save(uint32_t cause, uintptr_t pc, uintptr_t link, uintptr_t sp, uintptr_t addr);
/* Record that something died: a service that ended unexpectedly, a driver that gave up. For any kernel
 * component (not for traps: those use crash_save). Writes a "[crash] name: reason" line to the kernel log,
 * which syslogd puts in /var/log/messages within about a second, and keeps the last CRASH_NOTES of them, with
 * uptime and wall-clock time, for /proc/reset. Takes no lock and does not sleep; name and reason are copied. */
#define CRASH_NOTES 8
void crash_note(const char *name, const char *reason);
void fault_kernel(void) __attribute__((noreturn));    /* reset (or halt) after crash_save() */
void kpanic_arm(void);                  /* the next fault counts as a kernel fault (test command "kpanic") */
int  reliab_proc_reset(char *b, int max);
int  reliab_proc_watchdog(char *b, int max);
int  reliab_proc_syslog(char *b, int max);

/* ---- watchdog supervisor (kernel/watchdog.c) ---- */
void wdt_init(void);                    /* creates the low-priority supervisor task "wdtd" */
/* Code that keeps the CPU away from the supervisor for a long time (OTA with interrupts off, a
 * long flash operation) calls wdt_stretch(upper bound in ms) before and wdt_stretch_end() after.
 * Calls nest. While stretched, the supervisor does not feed. The hardware counts on with
 * interrupts off, so this works there too. No effect if the watchdog is not running. */
void wdt_stretch(uint32_t max_ms);
void wdt_stretch_end(void);

/* ---- persistent kernel log (kernel/syslog.c, apps/syslogd.c) ---- */
void syslog_init(void);
bool syslog_fs_has_room(void);          /* enough free blocks to write a log? */
void syslog_flush(void);                /* append new kernel log lines to /var/log/messages now */
void syslog_request_flush(void);        /* ask the daemon to flush within a second (usable from a trap) */
bool syslog_flush_requested(void);
uint32_t syslog_pending(void);          /* bytes of kernel log not yet written */

/* Reading the kernel log line by line (kernel/klog.c) */
struct klog_cursor { uint32_t pos; uint32_t lost; };    /* lost: bytes overwritten before they were read */
/* Next complete line without its newline (truncated to max-1), or -1 if none is complete yet.
 * *ms gets the uptime at which the line started. */
int      klog_next_line(struct klog_cursor *c, char *out, int max, uint32_t *ms);
uint32_t klog_unread(const struct klog_cursor *c);
