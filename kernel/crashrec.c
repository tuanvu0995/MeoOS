/* Reset reason and crash record.
 * A fault saves a compact record in the ".noinit" RAM section, which neither the startup code nor
 * the ROM boot code clears, so it survives a software or watchdog reset. At the next boot it is
 * checked (magic + checksum), printed to the kernel log - and from there syslogd appends it to
 * /var/log/messages - and erased. After a power-on the RAM content is random and is ignored. */
#include "kernel.h"
#include "reliab.h"
#include "display.h"
#include "clock.h"
#include "splash.h"
#include "proc.h"

#define CRASH_MAGIC 0xC3C4A5E2u              /* E2: pc, link, sp, addr became register-wide */

static struct crash_rec noinit_rec __attribute__((section(".noinit")));
static volatile bool kpanic_armed;
static struct crash_rec prev;               /* record found at this boot */
static bool have_prev;
static unsigned reset_raw;
static const char *reset_name = "unknown";
static enum reset_kind reset_kind;

static uint32_t rec_sum(const struct crash_rec *r)
{
    uint32_t h = 2166136261u;               /* FNV-1a over everything before 'sum' */
    const uint8_t *p = (const uint8_t *)r;
    for (size_t i = 0; i < offsetof(struct crash_rec, sum); i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

bool fault_is_kernel(void)
{
    return current_task->id == 0 || irq_nesting || kpanic_armed;
}

void kpanic_arm(void) { kpanic_armed = true; }

/* Called from the trap handler with interrupts off. Plain stores only: no heap, no locks. */
void crash_save(uint32_t cause, uintptr_t pc, uintptr_t link, uintptr_t sp, uintptr_t addr)
{
    struct crash_rec *r = &noinit_rec;
    r->magic = 0;                           /* invalid while it is being written */
    r->cause = cause; r->pc = pc; r->link = link; r->sp = sp; r->addr = addr;
    r->uptime_ms = ticks;
    r->task_id = (uint32_t)current_task->id;
    r->flags = fault_is_kernel() ? CRASH_KERNEL : 0;
    for (int i = 0; i < 16; i++) r->task[i] = current_task->name[i];
    r->task[15] = 0;
    r->magic = CRASH_MAGIC;
    r->sum = rec_sum(r);
    syslog_request_flush();                 /* get the EXCEPTION lines to flash soon (task faults) */
}

/* ---- deaths reported by kernel components ---- */
static struct { char name[16], reason[48]; uint32_t uptime_ms, wall; } notes[CRASH_NOTES];
static uint32_t nnotes;                     /* total so far; the newest is notes[(nnotes - 1) % CRASH_NOTES] */

void crash_note(const char *name, const char *reason)
{
    irq_state_t f = arch_irq_save();
    uint32_t i = nnotes++ % CRASH_NOTES;
    strlcpy(notes[i].name, name ? name : "?", sizeof(notes[i].name));
    strlcpy(notes[i].reason, reason ? reason : "", sizeof(notes[i].reason));
    notes[i].uptime_ms = ticks;
    notes[i].wall = time_now();
    arch_irq_restore(f);
    kprintf("[crash] %s: %s\n", notes[i].name, notes[i].reason);
    syslog_request_flush();
}

void reliab_boot(void)
{
    syslog_init();
    reset_kind = platform_reset_reason(&reset_raw, &reset_name);
    kprintf("[boot] reset reason: %s (%s, code %u)\n",
            reset_kind == RESET_POWERON ? "power-on" : reset_kind == RESET_SOFTWARE ? "software reset" :
            reset_kind == RESET_WATCHDOG ? "WATCHDOG" : reset_kind == RESET_BROWNOUT ? "BROWN-OUT" : "other",
            reset_name, reset_raw);
    struct crash_rec *r = &noinit_rec;
    if (r->magic == CRASH_MAGIC && r->sum == rec_sum(r) && reset_kind != RESET_POWERON) {
        prev = *r;
        have_prev = true;
        if (platform_screen_hold) platform_screen_hold();
        kprintf("[crash] record from the previous run: %s fault, task %u (%s), cause %u (%s), pc=%p link=%p sp=%p addr=%p, uptime %u ms\n",
                (prev.flags & CRASH_KERNEL) ? "KERNEL" : "task", (unsigned)prev.task_id, prev.task,
                (unsigned)prev.cause, arch_trap_name(prev.cause), (void *)prev.pc, (void *)prev.link,
                (void *)prev.sp, (void *)prev.addr, (unsigned)prev.uptime_ms);
    }
    memset(r, 0, sizeof(*r));               /* consumed: a plain reboot later must not report it again */
}

/* The panic screen, from the record crash_save() has just written. False if there is no screen for it. */
static bool show_panic(bool restarts)
{
    const struct crash_rec *r = &noinit_rec;
    char why[64];
    ksnprintf(why, sizeof(why), "%s at %p", arch_trap_name(r->cause), (void *)r->pc);  /* addr is stale for most causes */
    if (why[0] >= 'a' && why[0] <= 'z') why[0] = (char)(why[0] - 'a' + 'A');
    return splash_panic(why, r->task, restarts);
}

/* A fault in the kernel: the record is already saved. Reset, or halt for debugging. */
void fault_kernel(void)
{
    smp_halt_others();                      /* the other cores must not go on working in a broken kernel */
#ifdef C3OS_FAULT_HALT
    show_panic(false);
    kprintf("    fault in the kernel, system halted (built with C3OS_FAULT_HALT). Press RESET.\n");
    platform_watchdog_stop();
    for (;;) { }
#else
    bool shown = show_panic(true);
    if (ticks < 10000) {                    /* crashing right after boot: do not reboot-loop at full speed */
        kprintf("    fault in the kernel soon after boot, resetting in 5 s\n");
        platform_delay_us(5000000);
    } else if (shown) {                     /* time to read the screen */
        kprintf("    fault in the kernel, resetting in 5 s\n");
        platform_delay_us(5000000);
    } else {
        kprintf("    fault in the kernel, resetting\n");
    }
    platform_reboot();
#endif
}

int reliab_proc_reset(char *b, int max)
{
    int n = ksnprintf(b, max, "reason: %s\ncode: %u\nname: %s\n",
                      reset_kind == RESET_POWERON ? "poweron" : reset_kind == RESET_SOFTWARE ? "software" :
                      reset_kind == RESET_WATCHDOG ? "watchdog" : reset_kind == RESET_BROWNOUT ? "brownout" :
                      reset_kind == RESET_OTHER ? "other" : "unknown", reset_raw, reset_name);
    /* what crashed and what died are names of other programs: not for an app */
    if (proc_confined(proc_current())) return n < max ? n : max - 1;
    if (!have_prev) n += ksnprintf(b + n, max - n, "crash: none\n");
    else n += ksnprintf(b + n, max - n,
                         "crash: %s task=%s id=%u cause=%u (%s) pc=%p link=%p sp=%p addr=%p uptime_ms=%u\n",
                         (prev.flags & CRASH_KERNEL) ? "kernel" : "task", prev.task, (unsigned)prev.task_id,
                         (unsigned)prev.cause, arch_trap_name(prev.cause), (void *)prev.pc, (void *)prev.link,
                         (void *)prev.sp, (void *)prev.addr, (unsigned)prev.uptime_ms);
    /* deaths noted since this boot (crash_note), oldest first: uptime in ms, wall-clock seconds, who, why */
    for (uint32_t k = nnotes > CRASH_NOTES ? nnotes - CRASH_NOTES : 0; k < nnotes && n < max - 1; k++)
        n += ksnprintf(b + n, max - n, "note: %u %u %s: %s\n", (unsigned)notes[k % CRASH_NOTES].uptime_ms,
                       (unsigned)notes[k % CRASH_NOTES].wall, notes[k % CRASH_NOTES].name, notes[k % CRASH_NOTES].reason);
    return n < max ? n : max - 1;
}
