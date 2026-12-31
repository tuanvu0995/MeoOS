/* signal.h - Linux signals for user processes (proc/signal.c; the frame on the user stack is the
 * architecture's, arch/<arch>/signal.c).
 *
 * What there is: a pending bit for each of the 64 signals with what is known about the first one that set it,
 * masks, handlers on the usual or an alternate stack, and the default actions "end the process" and "ignore".
 * No stopping and continuing, no core dumps, no queue of real-time signals.
 *
 * A handler runs when a thread returns to user mode: from a system call, a fault, or an interrupt, so also in
 * a thread that only computes. A thread on another core is interrupted for it.
 *
 * Waits: whoever sleeps on behalf of a process asks signal_pending() beside task_kill_pending() and gives up
 * with -EINTR; the call is then restarted or not by signal_deliver(). Waits for a disk are not interrupted. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct proc;
struct task;

#define SIG_COUNT 64                        /* signals 1 to 64; signal n is bit n - 1 */

/* What a thread has of its own (struct uthread, proc.h) */
struct usig {
    uint64_t mask;                          /* blocked */
    uint64_t pending;                       /* sent to this thread */
    uint64_t waiting;                       /* blocked ones that sigtimedwait() waits for */
    uint64_t saved_mask;                    /* to put back: sigsuspend, ppoll, epoll_pwait with a mask */
    uint64_t altsp, altsize;                /* sigaltstack(); altsize 0: none */
    bool     restore_mask;
    bool     ended;                         /* the thread has exited: it takes no more signals */
    uint64_t irq_frame[34], irq_sp;         /* registers and kernel stack of an interrupted thread while its
                                               handler is set up */
    volatile bool interrupt;                /* something is pending and not blocked: waits give up */
    bool     no_restart;                    /* the call that gave up is not to be made again */
};

/* What is known about a pending signal */
struct sig_info { int32_t code, pid; uint32_t uid; int32_t status; uint64_t addr; };

/* A handler as Linux's rt_sigaction() takes it on arm64 */
struct sig_action { uint64_t handler, flags, restorer, mask; };

/* What a process has, made at its first rt_sigaction() or rt_sigprocmask(); until then every signal has its
 * default action and nothing is blocked */
struct proc_sig {
    struct sig_action act[SIG_COUNT];
    uint64_t pending;                       /* sent to the process while every thread blocked it */
    struct sig_info info[SIG_COUNT];
};

void signal_no_restart(void);               /* a wait with a time limit gave up for a signal: EINTR, whatever the handler */
bool signal_pending(void);                  /* of the calling thread; false for a kernel task */

/* ---- what the rest of the process layer calls ----
 * The delivery functions are called only when the task has TF_SIGNAL (kernel.h). */
/* Return from system call `nr` whose first argument was x0: run a handler, restart the call. frame: the
 * registers that will be loaded. */
void signal_deliver(struct proc *p, uint64_t *frame, uint64_t nr, uint64_t x0);
/* The same after an interrupt: there is no call to restart */
void signal_deliver_interrupted(struct proc *p, uint64_t *frame);
/* A fault in user mode. True: a handler will run, the process goes on. */
bool signal_fault(struct proc *p, uint64_t *frame, uint64_t esr, uint64_t addr);
/* A child of `parent` can now be waited for. Called with interrupts masked. */
void signal_child_exit(struct task *parent, const struct task *child);
void signal_broken_pipe(struct proc *p);    /* a write gave -EPIPE: SIGPIPE for a program that handles it */
void signal_thread_exit(struct proc *p);    /* the calling thread ends: another one takes what waits */
void signal_proc_gone(struct proc *p);      /* the process ends: give back what it had */
/* execve(): p runs another program from here on, with one thread. Handlers go back to the default; what is
 * ignored stays ignored, and the mask and what is pending are kept. The alternate stack was in the old memory. */
void signal_exec(struct proc *p);
/* execve() from a further thread: what waits for it moves to the first thread, and it takes no more. Interrupts
 * masked. */
void signal_exec_hand_over(struct proc *p);
/* vfork(): child (not running yet) gets p's handlers, the calling thread's mask and alternate stack, and no
 * pending signal. false: no memory */
bool signal_vfork(struct proc *p, struct proc *child);
/* The signal mask of ppoll() and epoll_pwait(): in force until the call has returned. 0 or -errno */
long signal_temp_mask(struct proc *p, uint64_t mask_address, uint64_t size);

/* ---- architecture (arch/<arch>/signal.c) ---- */
/* An interrupt is about to return to `frame`. If that is user mode and the thread has a signal, it goes there
 * by way of the delivery, which runs as an ordinary piece of the thread's kernel code. Interrupts masked. */
void signal_interrupt(uint64_t *frame);
/* Put a signal frame for `sig` on the user stack below `sp` (0: the interrupted one) and point the registers at
 * the handler. False: the stack cannot take it. */
bool arch_signal_frame(struct proc *p, uint64_t *frame, int sig, const struct sig_info *info,
                       const struct sig_action *act, uint64_t old_mask, uint64_t sp,
                       uint64_t altsp, uint64_t altsize);
/* rt_sigreturn(): load the registers from the frame at the user stack pointer and give the mask it holds.
 * False: there is no good frame. */
bool arch_signal_return(struct proc *p, uint64_t *frame, uint64_t *mask);
/* What shared code needs of the registers: the user stack pointer, the result of the call, and "make the call
 * with first argument x0 again" */
/* What the fault the architecture's trap code passed to signal_fault() is to a program: its signal and si_code.
 * True: the fault has an address of its own; else si_addr is the instruction's. */
bool     arch_signal_fault_info(uint64_t esr, int *sig, int *code);
uint64_t arch_signal_stack_min(void);       /* AT_MINSIGSTKSZ: what one delivery takes of a stack */
uint64_t arch_signal_sp(const uint64_t *frame);
uint64_t arch_signal_pc(const uint64_t *frame);
long     arch_signal_result(const uint64_t *frame);
uint64_t arch_signal_arg(const uint64_t *frame, int n);    /* argument n of the call, still in its register */
void     arch_signal_restart(uint64_t *frame, uint64_t x0);
