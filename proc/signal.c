/* Linux signals (include/signal.h): sending, masks, handlers and the system calls around them.
 *
 * What a signal does is decided where it is sent when nothing can change it any more (not blocked, default or
 * ignored action), and when the thread returns from the kernel otherwise (signal_deliver()).
 *
 * Another process's state is looked at and changed with interrupts masked only: its end clears its pointer to
 * the process in the same way before anything is freed. A thread's `mask` is written by that thread alone. */
#include "proc.h"
#include "poll.h"
#include "c3os_syscall.h"
#include "pgrp.h"
#include "signal.h"

#define SIG_DFL_        0
#define SIG_IGN_        1
#define SIGILL_         4
#define SIGTRAP_        5
#define SIGBUS_         7
#define SIGFPE_         8
#define SIGKILL_        9
#define SIGSEGV_        11
#define SIGPIPE_        13
#define SIGCHLD_        17
#define SIGCONT_        18
#define SIGSTOP_        19
#define SIGTSTP_        20
#define SIGTTIN_        21
#define SIGTTOU_        22
#define SIGURG_         23
#define SIGWINCH_       28

#define SA_NODEFER_     0x40000000u
#define SA_RESETHAND_   0x80000000u
#define SA_ONSTACK_     0x08000000u
#define SA_RESTART_     0x10000000u

#define SS_ONSTACK_     1
#define SS_DISABLE_     2
#define MINSIGSTKSZ_    5120            /* a frame is about 4.7 KB */

#define SI_USER_        0
#define SI_TKILL_       (-6)

#define BIT(sig)        (1ull << ((sig) - 1))
#define UNBLOCKABLE     (BIT(SIGKILL_) | BIT(SIGSTOP_))
/* The default action of these is nothing (stopping and continuing are not there) */
#define DEFAULT_IGNORED (BIT(SIGCHLD_) | BIT(SIGURG_) | BIT(SIGWINCH_) | BIT(SIGCONT_) | BIT(SIGSTOP_) | \
                         BIT(SIGTSTP_) | BIT(SIGTTIN_) | BIT(SIGTTOU_))

static struct usig *mine(void) { return &uthread_current()->sig; }

bool signal_pending(void)
{
    const struct uthread *u = uthread_current();
    return u && u->sig.interrupt;
}

/* Interrupts masked */
static void update(const struct proc *p, struct uthread *u)
{
    struct usig *s = &u->sig;
    s->interrupt = ((s->pending | (p->sig ? p->sig->pending : 0)) & ~s->mask) != 0;
    if (!u->task) return;
    if (s->interrupt || s->restore_mask) u->task->flags |= TF_SIGNAL;       /* for the way out of the kernel */
    else u->task->flags &= (uint8_t)~TF_SIGNAL;
}

/* Interrupts masked. The thread looks at its signals again: get it out of what it sleeps in. */
static void wake(struct uthread *u)
{
    if (!u->task) return;
    struct cpu *c = u->task->cpu;
    if (c && c != this_cpu() && c->current == u->task) smp_kick(c);     /* it takes it on the way back */
    poll_wake(u->task->id);
    sem_post(&u->task->child_ended);                    /* wait4(); posts that pile up only make it look again */
    if (u->futex.link) sem_post(&u->futex.wake);        /* the wait looks at signal_pending() */
}

static struct proc_sig *state_of(struct proc *p)
{
    if (p->sig) return p->sig;
    task_nokill_enter();                /* nobody's until it is in the process */
    struct proc_sig *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (s) {
        memset(s, 0, sizeof(*s));
        irq_state_t f = arch_irq_save();
        bool first = !p->sig;
        if (first) p->sig = s;
        arch_irq_restore(f);
        if (!first) kfree(s);
    }
    task_nokill_leave();
    return p->sig;
}

/* Send `sig` to p, to one thread of it or (to NULL) to any. Interrupts masked. True: its default action is to
 * end the process and nothing holds it back, which is for the caller to do. */
static bool send(struct proc *p, struct uthread *to, int sig, const struct sig_info *info)
{
    uint64_t bit = BIT(sig);
    struct proc_sig *s = p->sig;
    if (!s) return !(DEFAULT_IGNORED & bit);            /* no handler and nothing blocked, ever */
    struct uthread *u = to;
    for (struct uthread *t = &p->first; !to && !u && t; t = t->next)
        if (!t->sig.ended && !(t->sig.mask & bit)) u = t;
    if (to && to->sig.ended) return false;
    bool blocked = !u || (u->sig.mask & bit);
    uint64_t handler = s->act[sig - 1].handler;
    if (!blocked) {
        if (handler == SIG_IGN_) return false;
        if (handler == SIG_DFL_) return !(DEFAULT_IGNORED & bit);
    }
    /* What is for the process stays with it: the thread that is told may end before it takes it */
    uint64_t *pending = to ? &to->sig.pending : &s->pending;
    if (!(*pending & bit)) s->info[sig - 1] = *info;
    *pending |= bit;
    if (!blocked) {
        u->sig.interrupt = true;
        if (u->task) u->task->flags |= TF_SIGNAL;
        wake(u);
    } else {                                            /* who waits for it in sigtimedwait() */
        for (struct uthread *t = &p->first; t; t = t->next)
            if ((!to || t == to) && !t->sig.ended && (t->sig.waiting & bit)) { wake(t); break; }
    }
    return false;
}

/* ---- delivery ---- */

void signal_no_restart(void) { mine()->no_restart = true; }

/* The lowest pending signal of the thread that is in `from`, taken off; 0: none */
static int take(struct proc *p, struct usig *s, uint64_t from, struct sig_info *info)
{
    int sig = 0;
    irq_state_t f = arch_irq_save();
    uint64_t set = (s->pending | (p->sig ? p->sig->pending : 0)) & from;
    if (set) {
        sig = __builtin_ctzll(set) + 1;
        if (s->pending & BIT(sig)) s->pending &= ~BIT(sig);
        else p->sig->pending &= ~BIT(sig);
        *info = p->sig ? p->sig->info[sig - 1] : (struct sig_info){ 0 };
    }
    update(p, uthread_current());
    arch_irq_restore(f);
    return sig;
}

#define NO_CALL (~0ull)             /* not on the way out of a call: an interrupt */

/* Calls that wait and are made again after a handler with SA_RESTART, or when no handler ran at all. The waits
 * that Linux never makes again (pselect6, ppoll, epoll_pwait, nanosleep, sigsuspend, sigtimedwait; signal(7)) are
 * not; a wait that only sometimes has a time limit says so itself (signal_no_restart). */
static bool restartable(uint64_t nr, const uint64_t *frame)
{
    /* FUTEX_WAIT counts its timeout from the call: made again it would wait all of it again. EINTR instead. */
    if (nr == 98 && (arch_signal_arg(frame, 1) & 0x7f) == 0 && arch_signal_arg(frame, 3)) return false;
    switch (nr) {
    case NO_CALL: case 22: case 72: case 73: case 101: case 115: case 133: case 137: case 139: return false;
    default: return true;
    }
}

static __attribute__((noreturn)) void end_by(struct proc *p, int sig)
{
    proc_group_exit(p, 128 + sig, sig == SIGSEGV_ ? EXIT_FAULT : EXIT_KILLED, 0);
}

/* Run the handler of `sig`. Changes what the thread blocks. */
static void enter_handler(struct proc *p, uint64_t *frame, int sig, const struct sig_info *info, uint64_t old_mask)
{
    struct usig *s = mine();
    struct sig_action act = p->sig->act[sig - 1];
    uint64_t sp = 0, at = arch_signal_sp(frame);
    bool on_alt = s->altsize && at > s->altsp && at <= s->altsp + s->altsize;
    if ((act.flags & SA_ONSTACK_) && s->altsize && !on_alt) sp = s->altsp + s->altsize;
    if (!arch_signal_frame(p, frame, sig, info, &act, old_mask, sp, s->altsp, s->altsize)) end_by(p, SIGSEGV_);
    irq_state_t f = arch_irq_save();
    s->mask |= (act.mask | (act.flags & SA_NODEFER_ ? 0 : BIT(sig))) & ~UNBLOCKABLE;
    if (act.flags & SA_RESETHAND_) p->sig->act[sig - 1].handler = SIG_DFL_;
    update(p, uthread_current());
    arch_irq_restore(f);
}

void signal_deliver(struct proc *p, uint64_t *frame, uint64_t nr, uint64_t x0)
{
    struct usig *s = mine();
    long result = arch_signal_result(frame);
    bool interrupted = result == -C3_EINTR && !s->no_restart && restartable(nr, frame);
    s->no_restart = false;
    struct sig_info info;
    for (;;) {
        int sig = take(p, s, ~s->mask, &info);
        if (!sig) break;
        uint64_t handler = p->sig ? p->sig->act[sig - 1].handler : SIG_DFL_;
        if (handler == SIG_IGN_ || (handler == SIG_DFL_ && (DEFAULT_IGNORED & BIT(sig)))) continue;
        if (handler == SIG_DFL_) end_by(p, sig);
        if (interrupted && (p->sig->act[sig - 1].flags & SA_RESTART_)) arch_signal_restart(frame, x0);
        uint64_t old = s->restore_mask ? s->saved_mask : s->mask;
        s->restore_mask = false;
        enter_handler(p, frame, sig, &info, old);
        return;                                 /* one handler at a time: the next after its rt_sigreturn */
    }
    if (s->restore_mask) {
        irq_state_t f = arch_irq_save();
        s->mask = s->saved_mask;
        s->restore_mask = false;
        update(p, uthread_current());
        arch_irq_restore(f);
    }
    if (interrupted && !task_kill_pending()) arch_signal_restart(frame, x0);
}

/* A write to what nobody reads: a program that asked to be told is. Others get the error, as before. */
void signal_broken_pipe(struct proc *p)
{
    if (!p->sig || p->sig->act[SIGPIPE_ - 1].handler <= SIG_IGN_) return;
    struct uthread *u = uthread_current();
    irq_state_t f = arch_irq_save();
    u->sig.pending |= BIT(SIGPIPE_);
    p->sig->info[SIGPIPE_ - 1] = (struct sig_info){ 0 };
    update(p, u);
    arch_irq_restore(f);
}

void signal_deliver_interrupted(struct proc *p, uint64_t *frame)
{
    signal_deliver(p, frame, NO_CALL, 0);
}

bool signal_fault(struct proc *p, uint64_t *frame, uint64_t esr, uint64_t addr)
{
    int sig, code;
    bool has_addr = arch_signal_fault_info(esr, &sig, &code);
    struct usig *s = mine();
    if (p->refused || !p->sig || p->sig->act[sig - 1].handler <= SIG_IGN_ || (s->mask & BIT(sig))) return false;
    struct sig_info info = { .code = code, .addr = has_addr ? addr : arch_signal_pc(frame) };
    enter_handler(p, frame, sig, &info, s->mask);
    return true;
}

void signal_child_exit(struct task *parent, const struct task *child)
{
    struct proc *p = parent->proc;
    if (!p) return;
    bool killed = child->exit.reason != EXIT_NORMAL;
    struct sig_info info = { .code = killed ? 2 : 1,        /* CLD_KILLED, CLD_EXITED */
                             .pid = child->id, .uid = child->uid, .status = killed ? child->exit.code & 127 : child->exit.code };
    send(p, NULL, SIGCHLD_, &info);                         /* its default is nothing */
}

void signal_proc_gone(struct proc *p)
{
    irq_state_t f = arch_irq_save();
    struct proc_sig *s = p->sig;
    p->sig = NULL;
    arch_irq_restore(f);
    kfree(s);
}

void signal_thread_exit(struct proc *p)
{
    struct uthread *me = uthread_current();
    irq_state_t f = arch_irq_save();
    me->sig.ended = true;
    for (uint64_t set = p->sig ? p->sig->pending : 0; set; set &= set - 1) {
        uint64_t bit = set & -set;
        for (struct uthread *u = &p->first; u; u = u->next)
            if (!u->sig.ended && !(u->sig.mask & bit)) {
                update(p, u);
                wake(u);
                break;
            }
    }
    arch_irq_restore(f);
}

bool signal_vfork(struct proc *p, struct proc *child)
{
    const struct usig *me = mine();
    child->first.sig.mask = me->mask;
    child->first.sig.altsp = me->altsp;
    child->first.sig.altsize = me->altsize;
    if (!p->sig) return true;
    struct proc_sig *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (!s) return false;
    memset(s, 0, sizeof(*s));
    irq_state_t f = arch_irq_save();
    memcpy(s->act, p->sig->act, sizeof(s->act));
    child->sig = s;
    arch_irq_restore(f);
    return true;
}

void signal_exec_hand_over(struct proc *p)
{
    struct usig *me = mine();
    p->first.sig.pending |= me->pending;
    me->pending = 0;
    me->ended = true;
}

void signal_exec(struct proc *p)
{
    irq_state_t f = arch_irq_save();
    struct proc_sig *s = p->sig;
    for (int i = 0; s && i < SIG_COUNT; i++)
        if (s->act[i].handler != SIG_IGN_) s->act[i] = (struct sig_action){ 0 };
        else s->act[i] = (struct sig_action){ .handler = SIG_IGN_ };
    p->first.sig.altsp = p->first.sig.altsize = 0;
    p->first.sig.ended = false;
    update(p, &p->first);
    arch_irq_restore(f);
}

long signal_temp_mask(struct proc *p, uint64_t mask_address, uint64_t size)
{
    uint64_t mask;
    if (!mask_address) return 0;
    if (size != sizeof(mask)) return -C3_EINVAL;
    if (copy_from_user(p, &mask, mask_address, sizeof(mask))) return -C3_EFAULT;
    struct usig *s = mine();
    irq_state_t f = arch_irq_save();
    s->saved_mask = s->mask;
    s->restore_mask = true;
    s->mask = mask & ~UNBLOCKABLE;
    update(p, uthread_current());
    arch_irq_restore(f);
    return 0;
}

/* ---- the calls ---- */

static long sys_rt_sigaction(struct proc *p, const uint64_t *a)
{
    int sig = (int)a[0];
    struct sig_action set, old;
    if (a[3] != 8 || sig < 1 || sig > SIG_COUNT) return -C3_EINVAL;
    if (a[1] && (sig == SIGKILL_ || sig == SIGSTOP_)) return -C3_EINVAL;
    if (a[1] && copy_from_user(p, &set, a[1], sizeof(set))) return -C3_EFAULT;
    struct proc_sig *s = state_of(p);
    if (!s) return -C3_ENOMEM;
    irq_state_t f = arch_irq_save();
    old = s->act[sig - 1];
    if (a[1]) {
        s->act[sig - 1] = set;
        /* what waits for an action that is now "nothing" is gone */
        if (set.handler == SIG_IGN_ || (set.handler == SIG_DFL_ && (DEFAULT_IGNORED & BIT(sig)))) {
            s->pending &= ~BIT(sig);
            for (struct uthread *u = &p->first; u; u = u->next) u->sig.pending &= ~BIT(sig);
        }
    }
    arch_irq_restore(f);
    return a[2] && copy_to_user(p, a[2], &old, sizeof(old)) ? -C3_EFAULT : 0;
}

static long sys_rt_sigprocmask(struct proc *p, const uint64_t *a)
{
    enum { BLOCK, UNBLOCK, SETMASK };
    struct usig *s = mine();
    uint64_t old = s->mask, set = 0;
    if (a[3] != 8) return -C3_EINVAL;
    if (a[1]) {
        if (a[0] > SETMASK) return -C3_EINVAL;
        if (copy_from_user(p, &set, a[1], sizeof(set))) return -C3_EFAULT;
        if (!state_of(p)) return -C3_ENOMEM;        /* from now on a signal may have to wait */
        irq_state_t f = arch_irq_save();
        s->mask = (a[0] == BLOCK ? old | set : a[0] == UNBLOCK ? old & ~set : set) & ~UNBLOCKABLE;
        update(p, uthread_current());                               /* what was let through is delivered on the way out */
        arch_irq_restore(f);
    }
    return a[2] && copy_to_user(p, a[2], &old, sizeof(old)) ? -C3_EFAULT : 0;
}

static long sys_rt_sigpending(struct proc *p, const uint64_t *a)
{
    const struct usig *s = mine();
    if (a[1] != 8) return -C3_EINVAL;
    uint64_t set = (s->pending | (p->sig ? p->sig->pending : 0)) & s->mask;
    return copy_to_user(p, a[0], &set, sizeof(set)) ? -C3_EFAULT : 0;
}

static long sys_rt_sigsuspend(struct proc *p, const uint64_t *a)
{
    if (!a[0]) return -C3_EFAULT;
    long r = signal_temp_mask(p, a[0], a[1]);
    if (r) return r;
    poll_begin();
    while (!signal_pending() && !task_kill_pending()) poll_sleep(0);
    poll_end();
    return -C3_EINTR;
}

/* rt_sigtimedwait(set, info, timeout, size): take one of `set`, which the caller blocks */
static long sys_rt_sigtimedwait(struct proc *p, const uint64_t *a)
{
    uint64_t set, end = 0;
    int64_t ts[2];
    if (a[3] != 8) return -C3_EINVAL;
    if (copy_from_user(p, &set, a[0], sizeof(set))) return -C3_EFAULT;
    set &= ~UNBLOCKABLE;
    if (a[2]) {
        if (copy_from_user(p, ts, a[2], sizeof(ts))) return -C3_EFAULT;
        if (ts[0] < 0 || ts[0] > 1 << 30 || ts[1] < 0 || ts[1] >= 1000000000) return -C3_EINVAL;
        end = platform_time_us() + (uint64_t)ts[0] * 1000000 + (uint64_t)ts[1] / 1000;
    }
    struct sig_info info;
    struct usig *s = mine();
    long r;
    poll_begin();
    s->waiting = set;               /* from here on a sender of one of them wakes this thread */
    for (;;) {
        int sig = take(p, s, set, &info);
        if (sig) {
            int32_t out[32] = { sig, 0, info.code, 0, info.pid, (int32_t)info.uid, info.status };
            r = a[1] && copy_to_user(p, a[1], out, sizeof(out)) ? -C3_EFAULT : sig;
            break;
        }
        if (signal_pending() || task_kill_pending()) { r = -C3_EINTR; break; }
        uint64_t now = platform_time_us();
        if (a[2] && now >= end) { r = -C3_EAGAIN; break; }
        uint64_t ms = a[2] ? (end - now + 999) / 1000 : 0;      /* 0: no limit */
        poll_sleep(ms < 0x40000000 ? (uint32_t)ms : 0x40000000);
    }
    s->waiting = 0;
    poll_end();
    return r;
}

static long sys_rt_sigreturn(struct proc *p, const uint64_t *a)
{
    uint64_t *frame = (uint64_t *)a;        /* the arguments of a call are its registers */
    uint64_t mask;
    if (!arch_signal_return(p, frame, &mask)) end_by(p, SIGSEGV_);
    struct usig *s = mine();
    irq_state_t f = arch_irq_save();
    s->mask = mask & ~UNBLOCKABLE;
    update(p, uthread_current());
    arch_irq_restore(f);
    return arch_signal_result(frame);
}

static long sys_sigaltstack(struct proc *p, const uint64_t *a)
{
    struct { uint64_t sp; int32_t flags, pad; uint64_t size; } set, old;
    struct usig *s = mine();
    uint64_t at = arch_signal_sp(a);        /* the arguments of a call are its registers */
    bool on = s->altsize && at > s->altsp && at <= s->altsp + s->altsize;
    if (a[0] && copy_from_user(p, &set, a[0], sizeof(set))) return -C3_EFAULT;
    memset(&old, 0, sizeof(old));
    old.sp = s->altsp;
    old.size = s->altsize;
    old.flags = !s->altsize ? SS_DISABLE_ : on ? SS_ONSTACK_ : 0;
    if (a[0]) {
        if (on) return -C3_EPERM;
        if (set.flags & SS_DISABLE_) s->altsp = s->altsize = 0;
        else if (set.flags & ~SS_ONSTACK_) return -C3_EINVAL;
        else if (set.size < MINSIGSTKSZ_) return -C3_ENOMEM;
        else { s->altsp = set.sp; s->altsize = set.size; }
    }
    return a[1] && copy_to_user(p, a[1], &old, sizeof(old)) ? -C3_EFAULT : 0;
}

/* ---- sending ---- */

/* The thread `tid` of p, or NULL. Interrupts masked. */
static struct uthread *thread_of(struct proc *p, int tid)
{
    for (struct uthread *u = &p->first; u; u = u->next)
        if (u->task && u->task->id == tid) return u;
    return NULL;
}

static long kill_self(struct proc *p, int tid, int sig)
{
    if (!sig) return 0;
    struct sig_info info = { .code = tid ? SI_TKILL_ : SI_USER_, .pid = p->pid, .uid = current_task->uid };
    if (sig == SIGKILL_) proc_group_exit(p, 128 + sig, EXIT_KILLED, 0);
    irq_state_t f = arch_irq_save();
    struct uthread *to = tid ? thread_of(p, tid) : NULL;
    bool end = (!tid || to) && send(p, to, sig, &info);
    update(p, uthread_current());
    arch_irq_restore(f);
    if (tid && !to) return -C3_ESRCH;
    if (end) end_by(p, sig);
    return 0;                               /* a handler runs on the way out of this call */
}

/* A signal to another process. The caller has checked that it may. */
static long kill_other(struct proc *p, int pid, uint32_t serial, int sig)
{
    struct sig_info info = { .code = SI_USER_, .pid = p ? p->pid : 0, .uid = current_task->uid };
    bool end = true;
    irq_state_t f = arch_irq_save();
    struct task *t = task_at(pid);
    if (t->serial != serial) { arch_irq_restore(f); return 0; }     /* ended meanwhile */
    /* What task_kill() would refuse is refused before anything is sent or recorded */
    long no = t->flags & TF_ESSENTIAL ? -C3_EBUSY : current_task->uid && current_task->uid != t->uid ? -C3_EPERM : 0;
    if (no) { arch_irq_restore(f); return no; }
    struct proc *other = t->proc;
    if (other && sig != SIGKILL_) end = send(other, NULL, sig, &info);
    if (end) task_exit_note(t, 128 + sig, EXIT_KILLED, 0);          /* "killed by signal", not by 9 */
    arch_irq_restore(f);
    if (!end) return 0;
    int r = task_kill_serial(pid, serial);
    return r == KILL_NO_TASK || r == 0 ? 0 : r == KILL_PROTECTED ? -C3_EBUSY : r == KILL_DENIED ? -C3_EPERM : -C3_ESRCH;
}

/* The members of group g below `under` (NULL: all). from NULL: the terminal sends it. */
static int to_group(struct proc *from, const struct task *under, int g, int sig)
{
    int reached = 0;
    bool self = false;
    for (int i = 1; i < MAX_TASKS; i++) {
        irq_state_t f = arch_irq_save();
        const struct task *t = &tasks[i];
        bool member = t->state != T_FREE && t->state != T_ZOMBIE && t->state != T_ENDED && (t->proc || t->waitable) &&
                      pgrp_of(t) == g && (!under || task_descends(t, under));
        uint32_t serial = t->serial;
        arch_irq_restore(f);
        if (!member) continue;
        if (from && i == from->pid) self = true;            /* last: it may end the caller */
        else if (from && from->restrict_level) continue;    /* it signals itself only */
        else if (!sig || !kill_other(from, i, serial, sig) || !from) reached++;
    }
    if (self) {
        reached++;
        kill_self(from, 0, sig);
    }
    return reached;
}

int signal_group(struct proc *from, int g, int sig)
{
    return to_group(from, from->is_system ? NULL : task_home(current_task), g, sig);
}

int signal_foreground(const struct task *program, int g, int sig) { return to_group(NULL, program, g, sig); }

/* kill(pid, sig) and, with tid, tkill() and tgkill() */
static long send_to(struct proc *p, int pid, int sig, bool thread)
{
    if (sig < 0 || sig > SIG_COUNT) return -C3_EINVAL;
    /* kill(0) and kill(-g): the caller's group and group g, of each only what is the caller's own */
    if (!thread && (pid == 0 || pid < -1)) {
        int g = pid ? -pid : pgrp_of(task_home(current_task));
        return signal_group(p, g, sig) ? 0 : -C3_ESRCH;
    }
    bool own = pid == p->pid ||
               (pid >= MAX_TASKS && pid < task_top && task_at(pid)->proc == p);
    if (own) return kill_self(p, thread || pid >= MAX_TASKS ? (pid ? pid : current_task->id) : 0, sig);
    if (p->restrict_level) return -C3_EPERM;        /* a restricted process signals itself only */
    uint32_t serial;
    if (task_child_serial(pid, &serial))            /* its own child: exactly that task, never a later one */
        return sig ? kill_other(p, pid, serial, sig) : 0;
    /* The developer mark: further down its own descendants only, and nobody else's pid is told apart from none */
    if (proc_is_developer(p)) {
        if (pid < 1 || pid >= MAX_TASKS || !task_descends(&tasks[pid], p->first.task)) return -C3_ESRCH;
        if (tasks[pid].state == T_FREE || tasks[pid].state == T_ZOMBIE || tasks[pid].state == T_ENDED) return -C3_ESRCH;
        return sig ? kill_other(p, pid, tasks[pid].serial, sig) : 0;
    }
    /* No process has such a number (kill(-1), a process group, an ended thread of the caller): nobody is asked */
    if (pid < 1 || pid >= MAX_TASKS) return -C3_ESRCH;
    /* The permission first: who may not end others is not told which pids exist */
    long r = p->is_system ? 0 : perm_check(p, PERM_SYSTEM);
    if (r < 0) return r;
    if (tasks[pid].state == T_FREE || tasks[pid].state == T_ZOMBIE || tasks[pid].state == T_ENDED) return -C3_ESRCH;
    return sig ? kill_other(p, pid, tasks[pid].serial, sig) : 0;
}

static long sys_kill(struct proc *p, const uint64_t *a)   { return send_to(p, (int)a[0], (int)a[1], false); }
static long sys_tkill(struct proc *p, const uint64_t *a)  { return send_to(p, (int)a[0], (int)a[1], true); }
/* tgkill(tgid, tid, sig): the thread must be of that process. Of another one only its first can be named. */
static long sys_tgkill(struct proc *p, const uint64_t *a)
{
    int tgid = (int)a[0], tid = (int)a[1];
    bool mine_too = tid == p->pid || (tid >= MAX_TASKS && tid < task_top && task_at(tid)->proc == p);
    if (tgid == p->pid ? !mine_too : tid != tgid || mine_too) return -C3_ESRCH;
    return send_to(p, tid, (int)a[2], true);
}

SYSCALL(129, PERM_NONE, sys_kill);
SYSCALL(130, PERM_NONE, sys_tkill);
SYSCALL(131, PERM_NONE, sys_tgkill);
SYSCALL_FRAME(132, PERM_NONE, sys_sigaltstack);
SYSCALL(133, PERM_NONE, sys_rt_sigsuspend);
SYSCALL(134, PERM_NONE, sys_rt_sigaction);
SYSCALL(135, PERM_NONE, sys_rt_sigprocmask);
SYSCALL(136, PERM_NONE, sys_rt_sigpending);
SYSCALL(137, PERM_NONE, sys_rt_sigtimedwait);
SYSCALL_FRAME(139, PERM_NONE, sys_rt_sigreturn);
