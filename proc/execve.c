/* vfork(), execve() and fork(). The first two are how a program starts another the way posix_spawn() does it (docs/kernel/
 * processes-and-threads.md), and fork(), which makes a child that goes on with a copy of its parent's memory
 * (pmem_fork() in proc/umem.c; the pages are copied when one side writes them).
 *
 * vfork() makes a process with its own id, descriptors and signal handlers on its parent's memory (one more
 * reference on the struct pmem), and the calling thread sleeps until the child gives the memory back, by
 * execve() or by ending. execve() loads the new program beside the old one, into a struct proc that no task
 * runs, so that a failure leaves the caller as it was. Then the first thread of the process, out of
 * user_run(), ends the others and switches over; nothing on that way can fail. */
#include "composer.h"
#include "compose_gate.h"
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "win.h"
#include "poll.h"
#include "netapi.h"
#include "pathbuf.h"

#define SYSTEM_APPS "/system/apps/"

/* ---- the sleep of vfork() ---- */
/* Held by the sleeping thread and by the child: either may be killed first */
struct vfork_wait { sem_t released; uint8_t refs; };

static void wait_put(struct vfork_wait *w)
{
    irq_state_t f = arch_irq_save();
    bool last = !--w->refs;
    arch_irq_restore(f);
    if (last) kfree(w);
}

void proc_vfork_done(struct proc *p)
{
    task_nokill_enter();
    struct vfork_wait *w = p->lender;
    p->lender = NULL;
    if (w) {
        sem_post(&w->released);
        wait_put(w);
    }
    task_nokill_leave();
}

void proc_vfork_forget(struct uthread *u)
{
    task_nokill_enter();
    struct vfork_wait *w = u->vfork;
    u->vfork = NULL;
    if (w) wait_put(w);
    task_nokill_leave();
}

/* ---- vfork() ---- */
/* The child's copy of the descriptor table. An object that cannot have a second holder (a timer, some sockets) is
 * left out. */
static bool copy_descriptors(struct proc *p, struct proc *c)
{
    c->fd_limit = p->fd_limit;
    c->fd_hard = p->fd_hard;
    for (int fd = 0; fd < p->fd_slots; fd++) {
        const struct pfd *f = proc_fd(p, fd);       /* held: another thread's close() cannot take it */
        if (!f) continue;
        if (!proc_fd_reserve(c, fd)) return false;
        bool seen = false;
        for (int i = 0; i < fd && !seen; i++) {
            const struct pfd *o = proc_slot(c, i);
            seen = o->kind != PFD_FREE && o->ops == f->ops && o->obj == f->obj;
        }
        if (!seen && f->kind != PFD_TTY && !(f->ops && f->ops->ref && f->ops->ref(f->obj)) && !proc_folder_share(f))
            continue;
        *proc_slot(c, fd) = *f;
    }
    proc_fd_release(p, uthread_current());          /* held over the sleep, a close() would wait for it */
    return true;
}

/* Everything of a child that no task has yet */
static void child_free(struct proc *c)
{
    if (!c) return;
    perm_proc_exit(c);
    signal_proc_gone(c);
    for (int fd = 0; fd < c->fd_slots; fd++) proc_fd_close(c, fd);
    for (int i = 0; i < PROC_FD_MAX / PROC_FD_CHUNK - 1; i++) kfree(c->more_fds[i]);
    if (c->manifest && c->manifest_owned) kfree((void *)(uintptr_t)c->manifest);
    if (c->mem) pmem_put(c->mem);
    kfree(c->first.fpstate);
    kfree(c);
}

/* A new process like p: same program and rights, its own descriptors and handlers, on mem (p's own for vfork(),
 * a copy for fork()), whose reference it takes over also when it fails. sp: its stack, 0: the caller's. */
static struct proc *child_of_caller(struct proc *p, const uint64_t *frame, uint64_t sp, struct pmem *mem)
{
    struct proc *c = kmalloc_owner(sizeof(*c), OWNER_KERNEL);
    if (!c) { pmem_put(mem); return NULL; }
    memset(c, 0, sizeof(*c));
    c->fd_slots = PROC_FD_CHUNK;
    rmutex_init(&c->pos_lock);
    proc_mem_set(c, mem);
    c->uid = current_task->uid;
    c->gid = current_task->gid;
    memcpy(c->app_id, p->app_id, sizeof(c->app_id));
    memcpy(c->exe, p->exe, sizeof(c->exe));
    memcpy(c->label, p->label, sizeof(c->label));
    c->is_system = p->is_system;
    c->developer = p->developer;
    c->outside_loader = p->outside_loader;
    c->update_version = p->update_version;
    c->started_ms = p->started_ms;
    c->helper = p->helper;
    c->deny = p->deny;
    c->no_gpu = p->no_gpu;
    /* A vfork() child is there to load a program, which asks for the right to generate code again; a fork()
     * child goes on running the same program, with the code it made, so it keeps what p may */
    c->code = mem == p->mem ? p->code & CODE_PACKAGE : p->code;
    c->no_window = p->no_window;
    if (p->manifest && !p->manifest_owned) c->manifest = p->manifest;    /* in the kernel image */
    else if (p->manifest) {
        uint8_t *m = kmalloc_owner(p->manifest_len, OWNER_KERNEL);
        if (!m) goto fail;
        memcpy(m, p->manifest, p->manifest_len);
        c->manifest = m;
        c->manifest_owned = true;
    }
    c->manifest_len = c->manifest ? p->manifest_len : 0;
    if (!arch_thread_init(&c->first) || !arch_thread_frame(&c->first, frame, sp)) goto fail;
    arch_thread_inherit(&c->first);
    c->first.sched = sched_inherit(uthread_current()->sched);
    if (!signal_vfork(p, c) || !copy_descriptors(p, c)) goto fail;
    if (!c->outside_loader) perm_proc_start(c);
    return c;
fail:
    child_free(c);
    return NULL;
}

static void child_task(void *arg)
{
    struct proc *p = proc_current();
    if (p->first.set_tid) {                 /* fork() with CLONE_CHILD_SETTID: in its own memory, before it runs */
        int tid = p->pid;
        copy_to_user(p, p->first.set_tid, &tid, sizeof(tid));
        p->first.set_tid = 0;
    }
    long code = proc_user_run_frame(p, p->first.frame);
    sysupdate_ended(p, code);
    proc_destroy(current_task);
    task_exit_note(current_task, (int)(code & 0xff), EXIT_NORMAL, 0);
}

/* Give c, a child of p, a task and start it. Its pid, or -errno with c still the caller's. */
static int child_start(struct proc *p, struct proc *c)
{
    const struct task *home = task_home(current_task);
    task_make_room();
    irq_state_t f = arch_irq_save();        /* it must not run before the process is in its task */
    uint32_t maker = proc_maker_of(p);
    int pid = !proc_may_make(p, maker) ? -1 :
              task_create(current_task->name, child_task, NULL, PROC_KSTACK, current_task->prio, current_task->tty);
    if (pid >= 0) {
        struct task *t = &tasks[pid];
        t->maker = maker;
        memcpy(t->cwd, home->cwd, sizeof(t->cwd));
        c->pid = pid;
        if (!c->lender) c->mem->owner = pid;    /* a fork() child: its /proc/procs line counts its copy */
        c->first.task = t;
        t->thread = &c->first;
        t->proc = c;
        task_child_adopt(pid);
    }
    arch_irq_restore(f);
    return pid < 0 ? -C3_EAGAIN : pid;
}

long proc_vfork(struct proc *p, const uint64_t *frame, uint64_t sp)
{
    if (p->restrict_level || (p->deny & PROC_NO_SPAWN) || !compose_may_start(p->composer)) return -C3_EPERM;
    if (p->lender) return -C3_EINVAL;                       /* memory that is borrowed is not lent again */
    if (task_child_count() >= proc_child_limit(p)) return -C3_EAGAIN;
    struct uthread *u = uthread_current();

    task_nokill_enter();                    /* nothing is reachable for the reaper until the child has its task */
    long r = -C3_ENOMEM;
    struct vfork_wait *w = kmalloc_owner(sizeof(*w), OWNER_KERNEL);
    if (w) pmem_get(p->mem);
    struct proc *c = w ? child_of_caller(p, frame, sp, p->mem) : NULL;
    if (c) {
        memset(w, 0, sizeof(*w));           /* an empty semaphore */
        w->refs = 2;
        c->lender = w;
        r = child_start(p, c);
    }
    if (r >= 0) u->vfork = w;               /* given back by proc_thread_release() if we are killed asleep */
    else {
        child_free(c);
        kfree(w);
    }
    task_nokill_leave();
    if (r < 0) return r;
    sem_wait(&w->released);                 /* a kill ends the wait; a signal's handler runs after it */
    proc_vfork_forget(u);
    return r;
}

/* fork(): clone() with SIGCHLD and nothing shared. The child gets a copy of the memory (pmem_fork), the calling
 * thread alone, and returns 0 from the call. sp: its stack, 0: the caller's; set_tid, clear_tid: the addresses of
 * CLONE_CHILD_SETTID and _CLEARTID, or 0. */
long proc_fork(struct proc *p, const uint64_t *frame, uint64_t sp, uint64_t set_tid, uint64_t clear_tid)
{
    if (p->restrict_level || (p->deny & PROC_NO_SPAWN) || !compose_may_start(p->composer)) return -C3_EPERM;
    if (p->lender) return -C3_EINVAL;           /* borrowed memory: the child of a vfork() loads a program first */
    if (task_child_count() >= proc_child_limit(p)) return -C3_EAGAIN;
    if (!proc_spare(p)) return -C3_ENOMEM;      /* page tables and a kernel stack come out of the pool */

    task_nokill_enter();                    /* nothing is reachable for the reaper until the child has its task */
    long r = -C3_ENOMEM;
    struct pmem *m = pmem_fork(p, 0);
    struct proc *c = m ? child_of_caller(p, frame, sp, m) : NULL;
    if (c) {
        c->first.clear_tid = clear_tid;
        c->first.set_tid = set_tid;
        r = child_start(p, c);
    }
    if (r < 0) child_free(c);               /* a child that started may be gone already: c is not ours */
    task_nokill_leave();
    return r;
}

/* ---- execve() ---- */
struct exec_image {
    struct proc proc;           /* what exec_load() filled; no task runs it */
    uint64_t pc, sp;
    uint64_t sig_mask;                  /* of the calling thread: the new program keeps it */
    struct { uint64_t list; uint32_t tid; } robust[PROC_THREADS];   /* of the threads that end: their robust */
    int nrobust;                                                    /* mutexes are left as by dead owners */
};

/* The arguments and the environment, copied before anything else: they are in the memory that will go */
struct exec_args {
    char *argv[PROC_ARGS_MAX + 1], *envp[PROC_ENV_MAX + 1];
    int argc;
    char text[PROC_ARGS_BYTES + PROC_ENV_BYTES];
};

static long copy_args(struct proc *p, struct exec_args *x, uint64_t uargv, uint64_t uenvp)
{
    static char none[] = "";
    long argc = 0, e;
    x->argv[0] = x->envp[0] = NULL;
    if (uargv && (argc = proc_copy_strings(p, uargv, x->argv, PROC_ARGS_MAX, x->text, PROC_ARGS_BYTES)) < 0) return argc;
    if (uenvp && (e = proc_copy_strings(p, uenvp, x->envp, PROC_ENV_MAX, x->text + PROC_ARGS_BYTES, PROC_ENV_BYTES)) < 0) return e;
    if (!argc) {                                    /* as Linux: a program always has an argv[0] */
        x->argv[0] = none;
        x->argv[1] = NULL;
        argc = 1;
    }
    x->argc = (int)argc;
    return 0;
}

/* The x bit, for the caller's user. A program of the system image has no file; a helper is a program by its
 * place in the package. */
long proc_may_execute(const char *path)
{
    struct vstat st;
    if (!strncmp(path, SYSTEM_APPS, sizeof(SYSTEM_APPS) - 1))
        return proc_app_absent(path + sizeof(SYSTEM_APPS) - 1) ? -C3_ENOENT : 0;
    if (vfs_stat(path, &st)) return -C3_ENOENT;
    if (st.type != VT_FILE) return -C3_EACCES;
    unsigned bits = !current_task->uid ? 0111 : current_task->uid == st.uid ? 0100 :
                    current_task->gid == st.gid ? 0010 : 0001;
    return st.mode & bits ? 0 : -C3_EACCES;
}

static void image_free(struct exec_image *img)
{
    if (!img) return;
    if (img->proc.manifest && img->proc.manifest_owned) kfree((void *)(uintptr_t)img->proc.manifest);
    if (img->proc.mem) pmem_put(img->proc.mem);
    kfree(img);
}

/* Load the program at path beside the running one. In a no-kill section. */
static long load_image(struct proc *p, const char *path, struct exec_args *x, const struct proc_start *st,
                       struct exec_image **out)
{
    struct exec_image *img = kmalloc_owner(sizeof(*img), OWNER_KERNEL);
    if (!img) return -C3_ENOMEM;
    memset(img, 0, sizeof(*img));
    struct proc *n = &img->proc;
    n->pid = p->pid;
    n->uid = current_task->uid;
    n->gid = current_task->gid;
    n->deny = p->deny;
    n->no_gpu = p->no_gpu;                      /* p keeps its own through the switch */
    n->developer = p->developer;                /* kept, if the new program may have it (exec_load) */
    n->helper = st->helper;
    struct pmem *mem = pmem_new(p->pid);
    if (!mem) { image_free(img); return -C3_ENOMEM; }
    mem->mem_max = st->mem_max;
    proc_mem_set(n, mem);
    if (st->as_app && !proc_take_identity(n, st)) { image_free(img); return -C3_ENOMEM; }
    int r = exec_load(n, path, x->argc, x->argv, x->envp, &img->pc, &img->sp);
    if (r) { image_free(img); return r; }
    n->helper |= st->helper;
    img->sig_mask = uthread_current()->sig.mask;
    *out = img;
    return 0;
}

void proc_exec_discard(struct proc *p)
{
    task_nokill_enter();
    struct exec_image *img = p->next_image;
    p->next_image = NULL;
    image_free(img);
    task_nokill_leave();
}

/* Interrupts masked. A thread that has said goodbye (ended) has had its list walked. */
static void note_robust(struct exec_image *img, const struct uthread *u, int tid)
{
    if (!u->robust_list || u->sig.ended || img->nrobust == PROC_THREADS) return;
    img->robust[img->nrobust].list = u->robust_list;
    img->robust[img->nrobust++].tid = (uint32_t)tid;
}

bool proc_exec_switch(struct proc *p, uint64_t *pc, uint64_t *sp)
{
    struct exec_image *img = p->next_image;
    /* an exit_group() or a fault that came in between wins: proc_destroy() discards the image */
    if (!img || current_task->exit_set) return false;
    task_nokill_enter();                    /* from here on nothing can fail */
    irq_state_t f = arch_irq_save();
    note_robust(img, &p->first, p->pid);
    for (const struct uthread *u = p->first.next; u; u = u->next) note_robust(img, u, u->task->id);
    arch_irq_restore(f);
    task_threads_end();
    while (current_task->threads) sem_wait(&current_task->child_ended);
    p->next_image = NULL;
    proc_thread_release(p, &p->first);
    for (int i = 0; i < img->nrobust; i++) proc_robust_exit(p, img->robust[i].list, img->robust[i].tid);
    p->first.clear_tid = p->first.robust_list = 0;
    p->first.sig.mask = img->sig_mask;
    p->first.sig.restore_mask = false;

    proc_windows_close(p);
    composer_proc_end(p);                   /* the new program is not the composer, whatever it has open */
    p->composer = false;
    for (int fd = 0; fd < p->fd_slots; fd++)
        if (proc_fd_used(p, fd) && (proc_slot(p, fd)->flags & PFD_CLOEXEC)) {
            epoll_forget(p, fd);            /* as close(): a set that stays must not watch the next holder */
            proc_fd_close(p, fd);
        }
    net_close_retry();                      /* sockets among them are closed now, not some time later */

    perm_proc_exit(p);
    struct pmem *old = p->mem;
    void *old_manifest = p->manifest_owned ? (void *)(uintptr_t)p->manifest : NULL;
    struct proc *n = &img->proc;
    f = arch_irq_save();                    /* /proc/procs reads these */
    if (old->owner == p->pid) old->owner = 0;   /* a vfork child may stay on it: counted in its line then */
    proc_mem_set(p, n->mem);
    memcpy(p->app_id, n->app_id, sizeof(p->app_id));
    memcpy(p->exe, n->exe, sizeof(p->exe));
    p->is_system = n->is_system;
    p->outside_loader = n->outside_loader;
    p->helper = n->helper;
    p->code = n->code;
    p->developer = n->developer;
    p->manifest = n->manifest;
    p->manifest_owned = n->manifest_owned;
    p->manifest_len = n->manifest_len;
    p->update_version = n->update_version;
    p->started_ms = n->started_ms;
    p->hw_fault = false;
    arch_irq_restore(f);
    arch_proc_enter(p);                     /* the new address space, no thread pointer, cleared FP registers */
    pmem_put(old);                          /* off it now; a vfork() parent's stays with the parent */
    kfree(old_manifest);
    signal_exec(p);
    if (!p->outside_loader) {
        perm_proc_start(p);
        if (perm_jit_allowed(p)) p->code |= CODE_JIT;
    }
    const char *name = strrchr(p->exe, '/');
    strlcpy(current_task->name, name ? name + 1 : p->exe, sizeof(current_task->name));
    *pc = img->pc;
    *sp = img->sp;
    kfree(img);
    proc_vfork_done(p);
    task_nokill_leave();
    return true;
}

/* execve(path, argv, envp). Set-user-id and set-group-id bits are ignored. */
static long sys_execve(struct proc *p, const uint64_t *a)
{
    if (!compose_may_start(p->composer)) return -C3_EPERM;
    if (p->restrict_level || (p->deny & PROC_NO_SPAWN)) return -C3_EPERM;
    PATH_BUF(given);
    PATH_BUF(path);
    if (!given || !path) return -C3_ENOMEM;
    long r = strncpy_from_user(p, given, a[0], VPATH_MAX);
    if (r < 0) return r;
    if (!given[0]) return -C3_ENOENT;
    if (!strcmp(given, "/proc/self/exe")) strlcpy(given, p->exe, VPATH_MAX);    /* the program again */
    long bad = proc_realpath(p, current_task->cwd, given, VFS_FOLLOW_LAST, path);
    if (bad && !path[0]) return bad;
    struct proc_start st = { .mem_max = p->mem->mem_max };
    if ((r = proc_may_start(p, path, &st))) return r;          /* a refusal comes before "not there" */
    if (bad) return bad;
    if (!st.helper && (r = proc_may_execute(path))) return r;

    struct exec_args *x = kmalloc(sizeof(*x));      /* the caller's: freed with it if it is killed here */
    if (!x) return -C3_ENOMEM;
    r = copy_args(p, x, a[1], a[2]);
    struct exec_image *img = NULL;
    task_nokill_enter();                            /* the image is nobody's until it is in the process */
    if (!r) r = load_image(p, path, x, &st, &img);
    kfree(x);
    if (!r) {
        irq_state_t f = arch_irq_save();
        if (p->next_image || p->leaving) r = -C3_EINTR;     /* another thread was first: this one is ending */
        else {
            p->next_image = img;
            if (current_task->flags & TF_THREAD) {      /* this thread ends: hand over what it has */
                note_robust(img, uthread_current(), current_task->id);
                signal_exec_hand_over(p);
                p->first.sched = uthread_current()->sched;
            }
        }
        arch_irq_restore(f);
        if (r) image_free(img);
    }
    task_nokill_leave();
    if (r) return r;
    path_buf_put(given);                            /* nothing below returns, so nothing would free them */
    path_buf_put(path);
    given = path = NULL;
    /* The point of no return: the first thread switches over, wherever it is, and this call never returns */
    if (current_task->flags & TF_THREAD) {
        task_process_exit();
        task_exit();
    }
    user_return(p->kctx, 0);
}
SYSCALL_FRAME(SYS_execve, PERM_NONE, sys_execve);
