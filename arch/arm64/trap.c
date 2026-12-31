/* Exception and interrupt entry for AArch64. trap_handler() runs on the core's interrupt stack with
 * interrupts masked and the kernel lock held (include/smp.h): it is taken here when the interrupted code
 * had interrupts on (that code did not hold it; this includes user mode) and released when the code
 * returned to has interrupts on. A task that yields with interrupts masked therefore hands the lock to
 * the next task of this core. System calls and faults of user processes do not come through here but
 * through el0_sync_handler(), on the task's own stack, with interrupts on and without the lock. */
#include "kernel.h"
#include "reliab.h"
#include "proc.h"
#include "signal.h"

const char *arch_trap_name(uint32_t ec)         /* ESR_EL1.EC */
{
    switch (ec) {
    case 0x00: return "unknown reason";
    case 0x07: return "FP/SIMD access";
    case 0x15: return "svc";
    case 0x20: case 0x21: return "instruction abort";
    case 0x22: return "PC alignment fault";
    case 0x24: case 0x25: return "data abort";
    case 0x26: return "SP alignment fault";
    case 0x2f: return "SError";
    case 0x30: case 0x31: return "breakpoint";
    case 0x3c: return "brk instruction";
    default:   return "unknown";
    }
}

#define SPSR_I 0x80                     /* interrupts masked in the saved state */
static void switch_user_state(struct task *prev, struct task *next);

void arch_print_interrupted(void)
{
    uint64_t *f = this_cpu()->irq_frame;
    if (f) kprintf("pc=%p lr=%p sp=%p spsr=%p", (void *)f[F_ELR], (void *)f[F_LR], (void *)(f + F_WORDS), (void *)f[F_SPSR]);
}

void trap_handler(uint32_t type, uint64_t *frame)
{
    if (!(frame[F_SPSR] & SPSR_I)) kernel_lock();
    struct cpu *c = this_cpu();
    if (type == 1) {                    /* IRQ */
        c->in_irq++;
        c->irq_frame = frame;
        platform_irq(0);
        c->irq_frame = NULL;
        c->in_irq--;
    } else {
        uint64_t esr, far;
        __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
        __asm__ volatile("mrs %0, far_el1" : "=r"(far));
        uint32_t ec = (uint32_t)(esr >> 26) & 0x3f;
        if (type == 0 && ec == 0x15) {  /* svc: only syscall 0 = yield for now (ELR already points past it) */
            c->resched = 1;
        } else {
            kprintf("\n*** EXCEPTION %s (vector %u, EC=0x%x, ESR=%p) in task %d (%s)\n", arch_trap_name(ec), type,
                    ec, (void *)esr, current_task->id, current_task->name);
            kprintf("    pc=%p far=%p lr=%p sp=%p\n", (void *)frame[F_ELR], (void *)far,
                    (void *)frame[F_LR], (void *)(frame + F_WORDS));
            kprintf("    x0=%p x1=%p x2=%p x3=%p\n", (void *)frame[F_X0], (void *)frame[F_X1],
                    (void *)frame[F_X2], (void *)frame[F_X3]);
            crash_save(ec, frame[F_ELR], frame[F_LR], (uintptr_t)(frame + F_WORDS), far);
            task_fault();
        }
    }
    if (c->resched) {
        struct task *prev = current_task;
        sched_pick();
        if (current_task != prev) switch_user_state(prev, current_task);
    }
    /* From here on only the frame of the task being resumed is touched, and no other core can run that
     * task (it is this core's current task), so the lock can go if that task does not hold it. */
    frame = current_task->sp;
    if (current_task->flags & TF_SIGNAL) signal_interrupt(frame);       /* a signal for a thread in user mode */
    if (!(frame[F_SPSR] & SPSR_I)) kernel_unlock();
}

/* ---- user processes ---- */

void fp_save(void *state);
void fp_restore(const void *state);
#define FP_STATE_SIZE 528

/* FP/SIMD: the kernel never uses these registers (-mgeneral-regs-only), user code may at any time
 * (CPACR_EL1.FPEN = no trap on every core, start.S). The registers of a process are saved when it leaves a
 * core and loaded when it gets one, at once and on that core: the process may be resumed by any core, so
 * nothing about its state can be left behind in the registers of the one it ran on. */

/* Another task got the core (called inside the trap, interrupts off, kernel lock held): save the state of
 * the process that leaves and install the address space, the thread pointer and the FP registers of the
 * one that comes. */
static void switch_user_state(struct task *prev, struct task *next)
{
    struct proc *np = next->proc;
    struct uthread *pt = prev->thread, *nt = next->thread;
    if (pt) {
        __asm__ volatile("mrs %0, tpidr_el0" : "=r"(pt->tls));
        if (pt->fpstate) fp_save(pt->fpstate);
    }
    if (nt) {
        __asm__ volatile("msr tpidr_el0, %0" : : "r"(nt->tls));
        if (nt->fpstate) fp_restore(nt->fpstate);
    }
    mm_switch(np && !np->gone ? &np->mem->mm : NULL);    /* not one that is being destroyed (arch_proc_gone) */
}

void arch_set_tls(struct uthread *u) { __asm__ volatile("msr tpidr_el0, %0" : : "r"(u->tls)); }

/* Memory the architecture keeps per thread: the FP/SIMD state, cleared (a new thread starts with cleared
 * registers). False if there is no memory. */
bool arch_thread_init(struct uthread *u)
{
    void *st = kmalloc_owner(FP_STATE_SIZE, OWNER_KERNEL);
    if (!st) return false;
    memset(st, 0, FP_STATE_SIZE);
    irq_state_t f = arch_irq_save();    /* a task switch reads the pointer */
    u->fpstate = st;
    arch_irq_restore(f);
    return true;
}

void arch_thread_inherit(struct uthread *u)
{
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(u->tls));
    if (u->fpstate) fp_save(u->fpstate);    /* the kernel uses no FP register: they still hold the caller's */
}

void arch_proc_enter(struct proc *p)
{
    struct uthread *u = &p->first;
    irq_state_t f = arch_irq_save();
    u->tls = 0;                         /* a new process starts without a thread pointer: while it was being set up,
                                           a task switch may have saved the register of whoever ran before into it */
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(u->tls));
    mm_switch(&p->mem->mm);
    /* Cleared registers, not what another process left in this core's: the state is cleared here and not
     * only when it was allocated, because the task has been switched out since (exec reads files), and each
     * time the registers of the core, whoever used them last, were saved into it. */
    if (u->fpstate) {
        memset(u->fpstate, 0, FP_STATE_SIZE);
        fp_restore(u->fpstate);
    }
    arch_irq_restore(f);
}

void arch_proc_gone(struct proc *p)
{
    irq_state_t f = arch_irq_save();
    p->gone = true;                     /* the task may be switched out and in again before the process is freed */
    if (current_task->proc == p) mm_switch(NULL);
    arch_irq_restore(f);
}

_Static_assert(USER_FRAME_WORDS == F_WORDS, "struct uthread frame");

bool arch_thread_frame(struct uthread *u, const uint64_t *a, uint64_t sp)
{
    uint64_t pc = a[F_ELR];                     /* 'a' is the frame of the system call */
    if (!sp) sp = a[F_SP0];
    if (pc < USER_BASE || pc >= USER_TOP || sp <= USER_BASE || sp > USER_TOP) return false;
    memcpy(u->frame, a, F_ELR * sizeof(u->frame[0]));       /* x0-x30 */
    u->frame[F_X0] = 0;
    u->frame[F_ELR] = pc;
    u->frame[F_SPSR] = 0;                       /* EL0, interrupts on: never taken from the caller */
    u->frame[F_SP0] = sp;
    return true;
}

static void leave_user_run(void (*unused)(void *), void *arg)
{
    struct proc *p = arg;
    user_return(p->kctx, (long)p->exit_code);
}

void *arch_proc_leave_frame(struct proc *p)
{
    /* kctx[12] is the kernel stack pointer user_run() was called with: everything below it is given up */
    return arch_stack_init((void *)(uintptr_t)p->kctx[12], leave_user_run, NULL, p);
}

static void user_crash(struct proc *p, const char *what, uint64_t esr, uint64_t far, uint64_t *frame)
{
    if (signal_fault(p, frame, esr, far)) return;       /* the program's handler takes it */
    kprintf("[proc] %s (pid %d): %s at pc=%p, address %p (ESR %p), sp=%p lr=%p: ended\n", current_task->name, p->pid,
            what, (void *)frame[F_ELR], (void *)far, (void *)esr, (void *)frame[F_SP0], (void *)frame[F_LR]);
    p->hw_fault = !p->refused;          /* not the memory limit */
    task_exit_note(current_task, 128 + 11, EXIT_FAULT, far);      /* ignored after proc_fault_fatal()'s */
    proc_exit(128 + 11);
}

/* A user process trapped (start.S: el0_sync). Runs on the task's kernel stack with interrupts on. */
void el0_sync_handler(uint64_t *frame, uint64_t esr, uint64_t far)
{
    struct proc *p = proc_current();
    uint32_t ec = (uint32_t)(esr >> 26) & 0x3f;
    if (!p) {                           /* cannot happen: only processes run in EL0 */
        kprintf("[proc] trap from user mode in task %d without a process\n", current_task->id);
        task_exit();
    }
    switch (ec) {
    case 0x15:                          /* svc: number in x8, arguments in x0-x5, result in x0 */
        p->syscalls++;
        uint64_t nr = frame[8], x0 = frame[F_X0];
        frame[F_X0] = (uint64_t)syscall_dispatch(p, nr, frame);
        if (current_task->flags & TF_SIGNAL) signal_deliver(p, frame, nr, x0);
        return;
    case 0x20: case 0x24: {             /* instruction / data abort from user mode */
        /* WnR, except for cache maintenance (CM): DC CVAU and IC IVAU report a write and need read access only */
        bool write = ec == 0x24 && (esr & (1 << 6)) && !(esr & (1 << 8));
        p->faults++;
        /* only a missing page or missing rights can be helped: an unaligned access, say, would fault again */
        unsigned why = (unsigned)esr & 0x3c;
        if ((why == 0x04 || why == 0x08 || why == 0x0c) && proc_fault(p, far, write, ec == 0x20)) return;
        proc_fault_fatal(p, far);       /* logs and records a memory limit, if that was why */
        user_crash(p, ec == 0x20 ? "jump to a bad address" : write ? "write to a bad address" : "read of a bad address", esr, far, frame);
        return;
    }
    default:
        user_crash(p, arch_trap_name(ec), esr, far, frame);
    }
}

/* Only what the kernel needs no further work for: FP and SIMD (saved per process) and the instruction
 * extensions that use those registers or none. */
uint64_t arch_user_hwcap(void)
{
    uint64_t pfr0, isar0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    unsigned aes = (unsigned)(isar0 >> 4) & 15, sha1 = (unsigned)(isar0 >> 8) & 15, sha2 = (unsigned)(isar0 >> 12) & 15;
    uint64_t cap = 0;
    if (((pfr0 >> 16) & 15) != 15) cap |= 1u << 0;          /* HWCAP_FP */
    if (((pfr0 >> 20) & 15) != 15) cap |= 1u << 1;          /* HWCAP_ASIMD */
    if (aes) cap |= 1u << 3;                                /* HWCAP_AES */
    if (aes > 1) cap |= 1u << 4;                            /* HWCAP_PMULL */
    if (sha1) cap |= 1u << 5;                               /* HWCAP_SHA1 */
    if (sha2) cap |= 1u << 6;                               /* HWCAP_SHA2 */
    if (arch_has_crc32()) cap |= 1u << 7;                   /* HWCAP_CRC32 */
    if (((isar0 >> 20) & 15) >= 2) cap |= 1u << 8;          /* HWCAP_ATOMICS */
    if (sha2 > 1) cap |= 1u << 21;                          /* HWCAP_SHA512 */
    return cap;
}
