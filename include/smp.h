/* Several CPU cores: per-CPU data, the kernel lock, calls between cores. See docs/kernel/smp.md.
 * Included by kernel.h (after struct task); do not include it on its own.
 *
 * Locking model: there is ONE kernel spinlock and a core holds it exactly while it has interrupts
 * masked. arch_irq_save() (include/hal.h) masks and takes it, arch_irq_restore() gives it back, the
 * trap code takes it on entry from code that had interrupts on and gives it back when it returns to
 * such code. So an arch_irq_save() section, an interrupt handler and the scheduler never run on two
 * cores at once, exactly as on one core. A task that sleeps does not keep the lock: it passes to
 * whatever the core runs next. Code that runs with interrupts on runs truly in parallel with code on
 * other cores and needs a semaphore, an rmutex or a short arch_irq_save() section for shared data. */
#pragma once

#ifndef MAX_CPUS                /* a platform that can use more says so in its soc.mk */
#define MAX_CPUS 8              /* cores the kernel can use; more cores of the machine stay off */
#endif
typedef uint32_t cpumask_t;     /* one bit per core */
_Static_assert(MAX_CPUS <= 8 * sizeof(cpumask_t), "a mask of cores holds them all");

#define CPU_NAME_MAX 52         /* x86 gives up to 48 characters */

struct cpu {
    void        *irq_stack_top; /* MUST be at offset 0: the trap entry code loads its stack from here */
    int          id;            /* index in cpus[] */
    bool         online;        /* takes part in scheduling */
    volatile int started;       /* set by the core itself as soon as it runs kernel code */
    struct task *current;       /* the task this core runs */
    struct task *idle;          /* its idle task (id 0, priority 0; never run by another core) */
    volatile int resched;       /* pick a task at the end of the current trap */
    volatile int in_irq;        /* non-zero while an interrupt handler runs on this core */
    bool         kicked;        /* a reschedule interrupt is on its way: do not send another */
    void        *irq_frame;     /* arch: saved context of the interrupted code while a handler runs */
    uint64_t     last_switch;   /* platform_time_us() of the last accounting point */
    uint64_t     busy_us, idle_us;  /* time spent in tasks / in the idle task, up to last_switch */
    uint32_t     same_task_since;   /* tick at which the running task last changed */
    char         name[CPU_NAME_MAX];    /* arch_cpu_name(), asked by the core itself: cores may differ */
    void        *mm;            /* address space loaded on this core (NULL: the kernel's only); set by smp_mm_set() */
};

extern struct cpu cpus[MAX_CPUS];
extern int smp_ncpus;           /* cores that are online (1 until smp_init() has started the others) */

/* The core this code runs on. Only meaningful with interrupts masked: with interrupts on the task may
 * be moved to another core at any instruction. */
static inline struct cpu *this_cpu(void) { return arch_current_task()->cpu; }

/* The running task. One register read, so it is correct at any time, also with interrupts on. */
#define current_task (arch_current_task())
/* Per-core scheduler state under its old names.
 * need_resched: read and write it with interrupts masked.
 * irq_nesting: read only, "is this code running in an interrupt handler?". Safe anywhere, also before the
 * scheduler runs and with interrupts on (a task then reads 0 whichever core it is on). */
#define need_resched (this_cpu()->resched)
#define irq_nesting  (smp_in_irq())
static inline int smp_in_irq(void)
{
    irq_state_t f = arch_irq_mask();
    int n = arch_current_task() ? this_cpu()->in_irq : 0;
    arch_irq_unmask(f);
    return n;
}

/* Memory barrier for the few places that share data between cores without a lock: a ring buffer with one
 * writer and one reader. The writer stores the data, smp_mb(), then moves its index; the reader reads
 * the index, smp_mb(), then the data. Without it another core may see the new index before the data. */
#define smp_mb() __sync_synchronize()

/* The kernel lock. Used by arch_irq_save/restore/enable and the trap code only; other code takes it by
 * masking interrupts. */
void kernel_lock(void);
void kernel_lock_task(void);
void kernel_unlock(void);
/* Called while a core waits for the kernel lock, interrupts off: an architecture does here what another core
 * waits for and cannot interrupt it for (amd64: TLB shootdown). */
void arch_spin_poll(void);

void smp_init(void);            /* boot core, once the scheduler runs: start the other cores */
void smp_secondary_main(void) __attribute__((noreturn));   /* first C code of a started core (from arch code) */
void smp_kick(struct cpu *c);   /* make another core reschedule (interrupts masked) */
void smp_ipi(void);             /* the platform calls it when the inter-processor interrupt arrives */

/* Take every other core out of work, for the end of a shutdown or restart: from then on they run only
 * their idle task, and the tasks they were running continue on the calling core. Nothing is cut short:
 * a task that holds a lock goes on (here) and releases it, so the caller may flush files afterwards.
 * Interrupts, the tick and the time keep working on core 0 even if it is one of the stopped cores.
 * Must be called with interrupts on (it waits for the other cores, which need the kernel lock to switch
 * away); returns when no other core runs a task. There is no way back. Only the first caller returns: a
 * second one sleeps for good. It does not stop tasks and does not stop writes: every task keeps running,
 * now on one core, so what must not happen after it has to be prevented by other means (vfs_shutdown()
 * keeps the file system lock).
 *
 * smp_halt_others is for a kernel that can no longer be trusted (a fault in the kernel, before the reset
 * or the halt): every other core stops dead at its next attempt to take the kernel lock and never runs
 * kernel code again. The caller holds the lock (it is in a trap) and keeps it. Nothing is flushed. */
void smp_stop_others(void);
/* Move the calling task to the boot core and keep it there (kernel/sched.c): for the end of a shutdown */
void task_to_boot_core(void);
void smp_halt_others(void);

/* Run fn(arg) on every other online core, in its interrupt handler (interrupts masked, kernel lock
 * held: keep it short), and return when all have finished. Call it with interrupts on. */
void smp_call_others(void (*fn)(void *arg), void *arg);

/* Busy and idle time of one core in microseconds since boot, including the stretch in progress.
 * Returns false if the core is not online. */
bool smp_cpu_times(int cpu, uint64_t *busy_us, uint64_t *idle_us);
uint64_t smp_idle_us(void);     /* idle time averaged over the online cores: "the" idle figure of the system */

/* Address spaces (for the process model; the kernel itself only stores the pointer).
 * smp_mm_set: this core now has 'mm' loaded (NULL: none). Call with interrupts masked, at the switch.
 * smp_mm_live_elsewhere: does another core have it loaded right now?
 * smp_tlb_shootdown: run flush(arg) on the other cores that have 'mm' loaded and wait for them; returns
 * at once when there is none. The caller flushes its own TLB. Call with interrupts on. */
void smp_mm_set(void *mm);
bool smp_mm_live_elsewhere(const void *mm);
void smp_tlb_shootdown(const void *mm, void (*flush)(void *arg), void *arg);
