/* What lets a program start another and talk to it (docs/kernel/syscall-design.md, "Starting programs"): pipe2(),
 * C3_spawn and wait4(). */
#include "compose_gate.h"
#include "devmark.h"
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "page.h"
#include "pipe.h"
#include "poll.h"
#include "helper.h"
#include "pathbuf.h"

#define PIPE_BYTES  (PIPE_MAX_PAGES * PIPE_PAGE)    /* capacity of a pipe2() pipe */
#define L_O_NONBLOCK 04000
#define L_O_CLOEXEC  02000000

_Static_assert(PIPE_PAGE == PAGE_SIZE, "a pipe page is a page of the pool");

/* ---- the limits on making processes ----
 * The task table is small and shared, so the limit on the children of one process does not do: children make
 * children. A process that an installed app makes carries the app's mark, and so does all that it makes in turn;
 * the marked processes of one app and user are counted together. What developer programs make is marked too.
 * No marked process takes the last free slots, so the system can still start its own. */
#define MAKER_DEVELOPER 1u

static bool is_installed(const struct proc *p) { return !p->is_system && !proc_is_developer(p); }

uint32_t proc_maker_of(const struct proc *p)
{
    if (!p) return 0;
    uint32_t mark = task_home(current_task)->maker;
    if (mark > MAKER_DEVELOPER) return mark;    /* whatever it runs now */
    if (!is_installed(p)) return proc_is_developer(p) ? MAKER_DEVELOPER : mark;
    uint32_t h = 2166136261u;
    for (const char *c = p->app_id; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    return h | 2;
}

bool proc_may_make(const struct proc *p, uint32_t maker)
{
    if (!maker) return true;
    int made;
    if (task_slots_free(maker, current_task->uid, &made) <= C3_SPAWN_SLOT_RESERVE) return false;
    return maker == MAKER_DEVELOPER || (p && proc_is_developer(p)) || made < C3_SPAWN_APP_HELPERS;
}

/* ---- pipes ---- */
/* One end of a pipe: an object that descriptors of one or several processes point to */
struct pipe_end {
    struct pipe *pipe;
    uint8_t refs;               /* processes that hold it */
    bool    writer, nonblock;   /* nonblock belongs to the open end, so every holder shares it */
};

/* Pipe buffers come from the page pool, not the small kernel heap. They are charged to no process; the limits
 * on descriptors and children bound them, and the reserve for the rest of the system is left alone. */
static void *pipe_page(void)
{
    return proc_spare(proc_current()) ? page_alloc(1) : NULL;
}

static long end_read(void *obj, void *buf, size_t n)
{
    struct pipe_end *e = obj;
    return pipe_read(e->pipe, buf, n, e->nonblock);
}

static long end_write(void *obj, const void *buf, size_t n)
{
    struct pipe_end *e = obj;
    return pipe_write(e->pipe, buf, n, e->nonblock);    /* -EPIPE and no signal when nobody reads */
}

static unsigned end_poll(void *obj)
{
    struct pipe_end *e = obj;
    poll_watch(e->pipe);                /* what kernel/pipe.c notifies */
    return pipe_poll(e->pipe, e->writer);
}

static bool end_more(void *obj) { return pipe_avail(((struct pipe_end *)obj)->pipe) > 0; }

static long end_nonblock(void *obj, bool on)
{
    ((struct pipe_end *)obj)->nonblock = on;
    return 0;
}

static bool end_ref(void *obj)
{
    struct pipe_end *e = obj;
    irq_state_t f = arch_irq_save();
    bool ok = e->refs < 255;
    if (ok) e->refs++;
    arch_irq_restore(f);
    return ok;
}

static void end_close(void *obj)
{
    struct pipe_end *e = obj;
    irq_state_t f = arch_irq_save();
    bool last = !--e->refs;
    arch_irq_restore(f);
    if (!last) return;
    if (pipe_close(e->pipe, e->writer)) pipe_free(e->pipe);     /* true for exactly one of the two ends */
    kfree(e);
}

/* Each end does its one direction, like a file opened for it */
static long no_read(void *obj, void *buf, size_t n)         { return -C3_EBADF; }
static long no_write(void *obj, const void *buf, size_t n)  { return -C3_EBADF; }
/* A restricted process keeps its pipes: a pipe carries bytes and no descriptors, to whoever had the other end */
static bool end_keep(void *obj)                             { return true; }
static const struct fdops read_ops  = { .read = end_read, .write = no_write, .close = end_close, .nonblock = end_nonblock,
                                        .ref = end_ref, .more = end_more, .poll = end_poll, .keep = end_keep };
static const struct fdops write_ops = { .read = no_read, .write = end_write, .close = end_close, .nonblock = end_nonblock,
                                        .ref = end_ref, .poll = end_poll, .keep = end_keep };

bool pipe_is(const struct pfd *f) { return f->ops == &read_ops || f->ops == &write_ops; }

long pipe_allocate_error(const struct pfd *f)
{
    if (f->ops == &write_ops) return -C3_ESPIPE;
    return f->ops == &read_ops ? -C3_EBADF : -C3_ENODEV;        /* not a pipe: nothing that holds bytes */
}

/* pipe2(fds, flags): fds[0] reads what is written to fds[1]. O_CLOEXEC sets FD_CLOEXEC: a new
 * process gets only the descriptors that are listed for it. */
static long sys_pipe2(struct proc *p, const uint64_t *a)
{
    int flags = (int)a[1];
    if (flags & ~(L_O_NONBLOCK | L_O_CLOEXEC)) return -C3_EINVAL;
    /* What is allocated here belongs to nobody until it is in a descriptor: no kill in between */
    task_nokill_enter();
    struct pipe *pipe = pipe_new_paged(PIPE_BYTES, pipe_page, page_free);
    struct pipe_end *end[2] = { kmalloc_owner(sizeof(struct pipe_end), OWNER_KERNEL),
                                kmalloc_owner(sizeof(struct pipe_end), OWNER_KERNEL) };
    if (!pipe || !end[0] || !end[1]) {
        pipe_free(pipe); kfree(end[0]); kfree(end[1]);
        task_nokill_leave();
        return -C3_ENOMEM;
    }
    int fd[2] = { -1, -1 };
    for (int i = 0; i < 2; i++) {
        *end[i] = (struct pipe_end){ pipe, 1, i == 1, (flags & L_O_NONBLOCK) != 0 };
        fd[i] = proc_fd_install(p, i ? &write_ops : &read_ops, end[i]);
        if (fd[i] < 0) {                        /* no descriptor free: give everything back */
            if (i) proc_fd_close(p, fd[0]);     /* closes the read end */
            else { pipe_close(pipe, false); kfree(end[0]); }
            if (pipe_close(pipe, true)) pipe_free(pipe);
            kfree(end[1]);
            task_nokill_leave();
            return fd[i];
        }
        proc_slot(p, fd[i])->flags = (uint32_t)(i | (flags & (L_O_NONBLOCK | L_O_CLOEXEC)));     /* O_RDONLY or O_WRONLY */
    }
    task_nokill_leave();
    if (copy_to_user(p, a[0], fd, sizeof(fd))) {
        proc_fd_close(p, fd[0]);
        proc_fd_close(p, fd[1]);
        return -C3_EFAULT;
    }
    return 0;
}
SYSCALL(SYS_pipe2, PERM_NONE, sys_pipe2);

/* ---- C3_spawn ---- */
/* The request, copied out of the caller once: everything is checked on this copy */
struct spawn_request {
    char  program[VPATH_MAX], cwd[VPATH_MAX], label[16];
    char *argv[PROC_ARGS_MAX + 1], *envp[C3_SPAWN_ENVC + 1];
    struct c3_spawn_fd fds[C3_SPAWN_FDS];
    struct proc_handover hand;
    char  text[PROC_ARGS_BYTES + C3_SPAWN_ENVB];
};

/* A NULL-ended list of strings at ulist: at most max of them and cap bytes. Their count, or -errno. */
long proc_copy_strings(struct proc *p, uint64_t ulist, char **out, int max, char *text, size_t cap)
{
    size_t used = 0;
    for (int n = 0;; n++) {
        uint64_t us;
        if (copy_from_user(p, &us, ulist + (uint64_t)n * 8, sizeof(us))) return -C3_EFAULT;
        if (!us) { out[n] = NULL; return n; }
        if (n == max || used >= cap) return -C3_E2BIG;
        long len = strncpy_from_user(p, text + used, us, cap - used);
        if (len < 0) return len == -C3_ENAMETOOLONG ? -C3_E2BIG : len;
        out[n] = text + used;
        used += (size_t)len + 1;
    }
}

static long copy_string(struct proc *p, char *to, uint64_t us, size_t cap)
{
    long len = strncpy_from_user(p, to, us, cap);
    return len < 0 ? len : 0;
}

static bool valid_label(const char *s)
{
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-')) return false;
    return true;
}

/* The listed descriptors of the caller, each object referenced once for the child. *tty is set when the
 * terminal is among them. */
static long take_fds(struct proc *p, struct spawn_request *r, uint32_t count, bool restricted, bool *tty)
{
    uint32_t used = 0;          /* child descriptors named so far */
    for (uint32_t i = 0; i < count; i++) {
        int from = r->fds[i].parent_fd, to = r->fds[i].child_fd;
        if (to < 0 || to >= PROC_FD_CHUNK || (used & (1u << to))) return -C3_EINVAL;
        used |= 1u << to;
        struct pfd *f = proc_fd(p, from);
        if (!f) return -C3_EBADF;
        if (f->kind != PFD_TTY && !(f->ops && f->ops->ref)) return -C3_EINVAL;     /* a folder, a socket */
        if (f->kind == PFD_TTY && restricted) return -C3_EINVAL;        /* a helper never reads the keyboard */
        bool seen = false;
        for (int j = 0; j < r->hand.count; j++) seen |= r->hand.item[j].pfd.ops == f->ops && r->hand.item[j].pfd.obj == f->obj;
        if (!seen && f->ops && f->ops->ref && !f->ops->ref(f->obj)) return -C3_EMFILE;
        *tty |= f->kind == PFD_TTY;
        r->hand.item[r->hand.count].pfd = *f;
        r->hand.item[r->hand.count].pfd.flags &= ~PFD_CLOEXEC;
        r->hand.item[r->hand.count].fd = to;
        r->hand.count++;
    }
    return 0;
}

/* Who may ask for a helper: the app's program, and what runs as a helper of it (also one of a library) */
static bool may_ask(const struct proc *p)
{
    return p->helper || helper_caller_ok(p->exe, p->app_id);
}

/* The one rule of who may start what, for C3_spawn and execve */
long proc_may_start(const struct proc *p, const char *path, struct proc_start *st)
{
    if (!compose_may_start(p->composer)) return -C3_EPERM;
    char owner[HELPER_NAME_MAX];
    bool helper = helper_path_id(path, owner);
    if (p->is_system) return helper ? -C3_EACCES : 0;       /* a helper runs as its app: only the app starts it */
    if (proc_is_developer(p) && !strncmp(path, "/system/", 8)) return -C3_EACCES;     /* none of the system's */
    if (proc_is_developer(p)) return helper ? -C3_EACCES : devmark_may_start(p, path);
    if (!may_ask(p)) return -C3_EPERM;
    /* which program: the sandbox knows the libraries the app depends on; no lock is held, it may sleep */
    if (!helper || !perm_helper_allowed(p, path)) return -C3_EACCES;
    uint32_t max = p->mem->mem_max;
    if (max && (!st->mem_max || st->mem_max > max)) st->mem_max = max;          /* never more */
    st->helper = true;
    if (strcmp(owner, p->app_id)) {         /* a helper of a library runs as the caller's app, not the library */
        st->as_app = p->app_id;
        st->as_manifest = p->manifest;
        st->as_manifest_len = p->manifest_len;
    }
    return 0;
}

/* What an installed app may ask for (docs/packages/helpers.md): a helper of its own package, by its bare name. The name in
 * the request becomes its path. A helper of a library it depends on is named by its whole path. A helper gets no
 * working directory or label of the caller's choice, and never more memory than the caller may have. */
static long helper_request(struct proc *p, const struct c3_spawn *q, struct spawn_request *r, struct proc_start *st)
{
    if (q->cwd || q->label) return -C3_EINVAL;
    if (r->program[0] != '/') {
        char name[HELPER_NAME_MAX];
        if (strlen(r->program) >= sizeof(name)) return -C3_EINVAL;
        strlcpy(name, r->program, sizeof(name));
        if (!helper_path(p->app_id, name, r->program, sizeof(r->program))) return -C3_EINVAL;
    }
    PATH_BUF(path);                         /* the path that is checked is the one that is opened */
    if (!path) return -C3_ENOMEM;
    long bad = proc_realpath(p, current_task->cwd, r->program, VFS_FOLLOW_LAST, path);
    if (bad && !path[0]) return bad;
    strlcpy(r->program, path, sizeof(r->program));
    long no = proc_may_start(p, r->program, st);
    return no ? no : bad;
}

static long spawn_from(struct proc *p, const struct c3_spawn *q, struct spawn_request *r)
{
    long e = copy_string(p, r->program, (uint64_t)(uintptr_t)q->program, sizeof(r->program));
    if (e) return e;
    long argc = proc_copy_strings(p, (uint64_t)(uintptr_t)q->argv, r->argv, PROC_ARGS_MAX, r->text, PROC_ARGS_BYTES);
    if (argc <= 0) return argc ? argc : -C3_EINVAL;
    if (q->envp) {
        e = proc_copy_strings(p, (uint64_t)(uintptr_t)q->envp, r->envp, C3_SPAWN_ENVC, r->text + PROC_ARGS_BYTES, C3_SPAWN_ENVB);
        if (e < 0) return e;
    }
    if (q->group < C3_SPAWN_NEW_GROUP) return -C3_EINVAL;
    struct proc_start st = { .uid = -1, .gid = -1, .child = true, .group = q->group, .envp = q->envp ? r->envp : NULL,
                             .mem_max = (q->mem_max_kb + PAGE_SIZE / 1024 - 1) / (PAGE_SIZE / 1024), .fds = &r->hand, .no_window = p->no_window,
                             .no_gpu = p->no_gpu,
                             .restrict_level = q->flags & C3_SPAWN_NO_PERMS ? PROC_COMPUTE : PROC_UNRESTRICTED,
                             .deny = (uint8_t)(p->deny | (q->flags & C3_SPAWN_MASK)) };    /* only ever more */
    bool developer = proc_is_developer(p);
    if (!p->is_system && !developer && (e = helper_request(p, q, r, &st))) return e;
    if (developer && !strchr(r->program, '/')) return -C3_EACCES;    /* a bare name is an app of the system */
    if ((p->is_system || developer) && strchr(r->program, '/')) {    /* ... not a path */
        PATH_BUF(path);
        if (!path) return -C3_ENOMEM;
        if ((e = proc_realpath(p, current_task->cwd, r->program, VFS_FOLLOW_LAST, path))) return e;
        strlcpy(r->program, path, sizeof(r->program));
        if (developer && (e = proc_may_start(p, r->program, &st))) return e;
    }
    if (q->over_win) {                                  /* a system app, and only a window of its own */
        if (!p->is_system) return -C3_EPERM;
        if (!proc_owns_win(p, (int)q->over_win)) return -C3_ENOENT;
        st.over_win = (int)q->over_win;
    }
    if (q->cwd) {
        PATH_BUF(given);
        struct vstat vs;
        if (!given) return -C3_ENOMEM;
        if ((e = copy_string(p, given, (uint64_t)(uintptr_t)q->cwd, VPATH_MAX))) return e;
        if ((e = proc_realpath(p, current_task->cwd, given, VFS_FOLLOW_LAST, r->cwd))) return e;
        if (vfs_stat(r->cwd, &vs)) return -C3_ENOENT;
        if (vs.type != VT_DIR) return -C3_ENOTDIR;
        st.cwd = r->cwd;
    }
    if (q->label) {
        if ((e = copy_string(p, r->label, (uint64_t)(uintptr_t)q->label, sizeof(r->label))))
            return e == -C3_ENAMETOOLONG ? -C3_EINVAL : e;
        if (!valid_label(r->label)) return -C3_EINVAL;
        st.label = r->label;
    }
    if (q->fd_count && copy_from_user(p, r->fds, (uint64_t)(uintptr_t)q->fds, q->fd_count * sizeof(r->fds[0])))
        return -C3_EFAULT;
    bool tty = false;
    e = take_fds(p, r, q->fd_count, st.restrict_level != PROC_UNRESTRICTED || st.deny, &tty);
    int pid = e ? (int)e : proc_spawn(r->program, (int)argc, r->argv, &st, tty ? current_task->tty : NULL, NULL);
    if (pid < 0) proc_handover_release(&r->hand);       /* on success they belong to the child */
    return pid;
}

static long sys_spawn(struct proc *p, const uint64_t *a)
{
    if (!compose_may_start(p->composer)) return -C3_EPERM;
    if (!p->is_system && !proc_is_developer(p) && !may_ask(p)) return -C3_EPERM;
    struct c3_spawn q;
    uint64_t size = a[1], least = offsetof(struct c3_spawn, group);   /* a program from before the groups */
    if (size < least || size > PAGE_SIZE) return size < least ? -C3_EINVAL : -C3_E2BIG;
    memset(&q, 0, sizeof(q));
    if (copy_from_user(p, &q, a[0], size < sizeof(q) ? (size_t)size : sizeof(q))) return -C3_EFAULT;
    for (uint64_t at = sizeof(q); at < size; at++) {    /* a longer request from a newer program: nothing we miss */
        char c;
        if (copy_from_user(p, &c, a[0] + at, 1)) return -C3_EFAULT;
        if (c) return -C3_E2BIG;
    }
    if ((q.flags & ~(C3_SPAWN_NO_PERMS | C3_SPAWN_MASK)) || q.fd_count > C3_SPAWN_FDS) return -C3_EINVAL;
    if (task_child_count() >= proc_child_limit(p)) return -C3_EAGAIN;
    struct spawn_request *r = kmalloc(sizeof(*r));      /* the caller's: freed with it if it is killed here */
    if (!r) return -C3_ENOMEM;
    r->hand.count = 0;
    task_nokill_enter();                                /* references are held until the child has them */
    long pid = spawn_from(p, &q, r);
    kfree(r);
    task_nokill_leave();
    return pid;
}
SYSCALL(C3_spawn, PERM_NONE, sys_spawn);

/* ---- wait4 ---- */
/* The exit record as a Linux wait status: an exit code in the second byte, or the signal that would have
 * ended it (the one sent; 9: killed or out of memory; 11: fault). A program that could not be loaded counts as
 * exit 127. */
static int wait_status(const struct task_exit *how)
{
    switch (how->reason) {
    case EXIT_NORMAL:  return (how->code & 0xff) << 8;
    case EXIT_FAULT:   return 11;
    case EXIT_NOSTART: return 127 << 8;
    case EXIT_KILLED:  return how->code > 128 ? (how->code - 128) & 127 : 9;       /* the signal that did it */
    default:           return 9;
    }
}

static long sys_wait4(struct proc *p, const uint64_t *a)
{
    int pid = (int)a[0], options = (int)a[2], status = 0;
    if (pid == 0 || pid < -1 || (options & ~C3_WNOHANG)) return -C3_EINVAL;
    /* the child's resource use (struct rusage, 144 bytes) is not kept: all zero */
    static const uint64_t no_usage[18];
    if (a[3] && copy_to_user(p, a[3], no_usage, sizeof(no_usage))) return -C3_EFAULT;
    if (a[1] && copy_to_user(p, a[1], &status, sizeof(status))) return -C3_EFAULT;     /* before a child is used up */
    struct task_exit how;
    int got = task_child_wait(pid, (options & C3_WNOHANG) != 0, &how);
    if (got <= 0) return got == -2 ? -C3_EINTR : got ? -C3_ECHILD : 0;
    status = wait_status(&how);
    if (a[1] && copy_to_user(p, a[1], &status, sizeof(status))) return -C3_EFAULT;
    return got;
}
SYSCALL(SYS_wait4, PERM_NONE, sys_wait4);
