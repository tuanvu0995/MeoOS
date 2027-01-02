/* Threads of a process: clone(), the two ways to exit, and what the kernel keeps per thread.
 *
 * A thread is a kernel task of its own (kernel/sched.c, TF_THREAD) that shares its first task's struct proc.
 * The first task is the process: its id is the pid, it owns the memory, the windows and the children, and it
 * is the one that tears the process down, only after every other thread has been collected. See
 * docs/kernel/syscall-design.md, "Threads". */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "abi.h"

/* ---- kernel stacks of further threads ----
 * From the page pool, several pages in a row. Creating and joining threads in a loop would search the pool
 * every time, so a few freed stacks are kept while any thread exists; the last one gives them all back. */
#define KSTACK_PAGES  (PROC_KSTACK / PAGE_SIZE)
#define KSTACK_CACHE  16
static void *stacks[KSTACK_CACHE];
static unsigned nstacks, stacks_in_use;

static void *stack_get(void)
{
    irq_state_t f = arch_irq_save();
    void *s = nstacks ? stacks[--nstacks] : NULL;
    if (!s) s = page_alloc(KSTACK_PAGES);
    if (s) stacks_in_use++;
    arch_irq_restore(f);
    return s;
}

static void stack_put(void *s)
{
    irq_state_t f = arch_irq_save();
    if (nstacks < KSTACK_CACHE) stacks[nstacks++] = s;
    else page_free_n(s, KSTACK_PAGES);
    if (!--stacks_in_use)
        while (nstacks) page_free_n(stacks[--nstacks], KSTACK_PAGES);
    arch_irq_restore(f);
}

/* ---- what a thread held ---- */
void proc_thread_release(struct proc *p, struct uthread *u)
{
    futex_leave(u);
    proc_vfork_forget(u);
    proc_fd_release(p, u);
    task_nokill_enter();
    if (u->pinned) page_free_n(u->pinned, u->npinned);
    u->pinned = NULL;
    u->npinned = 0;
    task_nokill_leave();
}

/* Called by the reaper for a dead further thread, which is off every core */
void task_thread_reap(struct task *t)
{
    struct proc *p = t->proc;
    struct uthread *u = t->thread;
    proc_thread_release(p, u);
    irq_state_t f = arch_irq_save();
    struct uthread **link = &p->first.next;
    while (*link && *link != u) link = &(*link)->next;
    if (*link) *link = u->next;
    arch_irq_restore(f);
    kfree(u->fpstate);
    stack_put(u->stack);
    kfree(u);
}

/* ---- leaving user_run() ---- */
void task_proc_leave(void)
{
    struct proc *p = proc_current();
    if (p && !p->leaving) user_return(p->kctx, (long)p->exit_code);
}

void *task_proc_leave_frame(struct task *t) { return arch_proc_leave_frame(t->proc); }

/* ---- clone() ---- */
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_THREAD         0x00010000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000     /* musl sets it; Linux ignores it */
#define CLONE_CHILD_SETTID   0x01000000
#define CLONE_VFORK          0x00004000
#define SIGCHLD_NR           17
#define THREAD_SHARES        (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD)
#define THREAD_FLAGS         (THREAD_SHARES | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | \
                              CLONE_CHILD_CLEARTID | CLONE_DETACHED)
#define FORK_TIDS            (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)   /* glibc's fork() sets both */

static void thread_main(void *arg)
{
    struct uthread *u = arg;            /* the switch to this task has loaded its address space and registers */
    arch_user_start(u->frame);
}

/* Has the calling process all the threads it may have? */
static bool threads_full(const struct proc *p)
{
    return 1u + task_home(current_task)->threads >= (p->restrict_level ? PROC_THREADS_RESTRICTED : PROC_THREADS);
}

/* Three kinds only: the threads of pthread_create(), which share everything, vfork() as posix_spawn() makes it,
 * and fork(), which shares nothing (both proc/execve.c). A player may call this too (proc/restrict.c): no flag
 * may ever make anything but a thread for it.
 * Arguments of Linux on arm64: flags, stack, parent_tid, tls, child_tid. */
static long sys_clone(struct proc *p, const uint64_t *a)
{
    uint64_t flags = a[0];
    /* a restricted process makes no process, not even this short-lived one */
    if (flags == VFORK_FLAGS) return p->restrict_level ? -C3_EPERM : proc_vfork(p, a, a[1]);
    if ((flags & ~(uint64_t)FORK_TIDS) == SIGCHLD_NR) {
        if (p->restrict_level) return -C3_EPERM;
        uint64_t ctid = a[ABI_CLONE_ARG_CTID];
        return proc_fork(p, a, a[1], flags & CLONE_CHILD_SETTID ? ctid : 0, flags & CLONE_CHILD_CLEARTID ? ctid : 0);
    }
    if (p->lender) return -C3_EINVAL;           /* no threads in borrowed memory */
    if ((flags & THREAD_SHARES) != THREAD_SHARES || (flags & ~(uint64_t)THREAD_FLAGS)) return -C3_EINVAL;
    if (!a[1]) return -C3_EINVAL;              /* any alignment, as on Linux: musl's x86-64 passes 16n+8 */
    if ((flags & CLONE_SETTLS) && !user_tls_ok(a[ABI_CLONE_ARG_TLS])) return -C3_EINVAL;

    /* Its kernel stacks count against its memory limit too. (Two threads that clone at once may both pass:
     * the memory limit is off by at most a thread per core.) */
    unsigned threads = 1u + task_home(current_task)->threads;
    if (threads_full(p)) return -C3_EAGAIN;
    if (p->mem->mem_max && p->mem->mm.pages + threads * KSTACK_PAGES > p->mem->mem_max) return -C3_EAGAIN;

    long r = -C3_ENOMEM;
    task_nokill_enter();                /* nothing below is reachable for the reaper until the task exists */
    struct uthread *u = kmalloc_owner(sizeof(*u), OWNER_KERNEL);
    if (!u) goto out;
    memset(u, 0, sizeof(*u));
    if (!arch_thread_init(u)) goto out_thread;
    u->stack = stack_get();
    if (!u->stack) goto out_fp;
    if (!arch_thread_frame(u, a, a[1])) { r = -C3_EINVAL; goto out_stack; }
    arch_thread_inherit(u);             /* the caller's FP and vector registers and control words, as on Linux */
    if (flags & CLONE_SETTLS) u->tls = a[ABI_CLONE_ARG_TLS];
    if (flags & CLONE_CHILD_CLEARTID) u->clear_tid = a[ABI_CLONE_ARG_CTID];
    u->sig.mask = uthread_current()->sig.mask;      /* a new thread blocks what its maker blocks */
    u->sched = sched_inherit(uthread_current()->sched);

    irq_state_t f = arch_irq_save();    /* looked at again and counted in one step: the limit of threads is exact */
    int id = threads_full(p) ? -1 : task_thread_create(u->stack, PROC_KSTACK, thread_main, u, u);
    arch_irq_restore(f);
    r = -C3_EAGAIN;
    if (id < 0) goto out_stack;
    u->task = task_at(id);
    f = arch_irq_save();
    u->next = p->first.next;
    p->first.next = u;
    arch_irq_restore(f);
    if (flags & CLONE_PARENT_SETTID) {
        int32_t tid = id;
        copy_to_user(p, a[2], &tid, sizeof(tid));       /* before it runs; a bad address is its own loss */
    }
    task_thread_start(id);
    r = id;
    goto out;
out_stack:
    stack_put(u->stack);
out_fp:
    kfree(u->fpstate);
out_thread:
    kfree(u);
out:
    task_nokill_leave();
    return r;
}
SYSCALL_FRAME(SYS_clone, PERM_NONE, sys_clone);

/* ---- exit ---- */
#define ROBUST_LIMIT  2048              /* as Linux: a broken list must not keep the thread for ever */
#define FUTEX_WAITERS 0x80000000u
#define FUTEX_DIED    0x40000000u
#define FUTEX_TID     0x3fffffffu

/* The thread ends while it may still hold robust mutexes: mark each as left by a dead owner and wake one */
static void robust_word(struct proc *p, uint64_t uaddr, uint32_t tid)
{
    if (uaddr & 3) return;
    bool locked;
    uint32_t *word = user_page_held(p, uaddr, true, &locked), old = 0;
    if (word) {
        old = __atomic_load_n(word, __ATOMIC_RELAXED);
        while ((old & FUTEX_TID) == tid &&
               !__atomic_compare_exchange_n(word, &old, (old & FUTEX_WAITERS) | FUTEX_DIED, false,
                                            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) { }
    }
    proc_mm_unlock(p, locked);
    if (word && (old & FUTEX_TID) == tid && (old & FUTEX_WAITERS)) futex_wake(p, uaddr, 1, ~0u, false);
}

void proc_robust_exit(struct proc *p, uint64_t list, uint32_t tid)
{
    struct { uint64_t next; int64_t offset; uint64_t pending; } head;
    if (!list || copy_from_user(p, &head, list, sizeof(head))) return;
    uint64_t entry = head.next;
    for (int i = 0; i < ROBUST_LIMIT && entry && entry != list; i++) {
        uint64_t next;
        if (copy_from_user(p, &next, entry, sizeof(next))) break;
        if (entry != head.pending) robust_word(p, entry + (uint64_t)head.offset, tid);
        entry = next;
    }
    if (head.pending) robust_word(p, head.pending + (uint64_t)head.offset, tid);
}

bool proc_wait_alone(struct proc *p)
{
    if (current_task->flags & TF_THREAD) return false;
    bool running = false;
    irq_state_t f = arch_irq_save();
    for (const struct uthread *u = p->first.next; u; u = u->next) running |= !u->exiting;
    arch_irq_restore(f);
    if (running) return false;
    while (current_task->threads) sem_wait(&current_task->child_ended);     /* only this thread could make another */
    return true;
}

/* What the other threads are told when one exits: pthread_join() waits for the cleared word */
static void say_goodbye(struct proc *p, struct uthread *u)
{
    irq_state_t f = arch_irq_save();
    u->exiting = true;                  /* before the word: who sees that cleared may call proc_wait_alone() */
    arch_irq_restore(f);
    proc_robust_exit(p, u->robust_list, (uint32_t)current_task->id);
    if (u->clear_tid) {
        uint32_t zero = 0;
        /* what the thread wrote is seen by the one that finds the word cleared */
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (!copy_to_user(p, u->clear_tid, &zero, sizeof(zero))) futex_wake(p, u->clear_tid, 1, ~0u, false);
    }
}

void proc_thread_exit(struct proc *p, int code)
{
    if (!proc_alone()) {
        say_goodbye(p, uthread_current());
        signal_thread_exit(p);
        if (current_task->flags & TF_THREAD) task_exit();
        /* the first thread: the process lives on in the others, and ends with the last of them */
        while (current_task->threads) sem_wait(&current_task->child_ended);
    }
    task_exit_note(current_task, code, EXIT_NORMAL, 0);
    proc_exit(code);
}

void proc_group_exit(struct proc *p, int code, int reason, uint64_t addr)
{
    if (!(current_task->flags & TF_THREAD)) {
        task_exit_note(current_task, code, reason, addr);
        proc_exit(code);                /* proc_destroy() ends the other threads */
    }
    task_exit_note(task_home(current_task), code, reason, addr);
    p->exit_code = (uint32_t)code;
    task_threads_end();
    irq_state_t f = arch_irq_save();
    if (!p->leaving) task_process_exit();
    arch_irq_restore(f);
    task_exit();
}
