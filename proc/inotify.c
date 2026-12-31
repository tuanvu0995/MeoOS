/* inotify_init1(), inotify_add_watch() and inotify_rm_watch() (Linux 26, 27, 28) over fs/fsnotify.c.
 *
 * Who may watch: whoever may read the file or list the folder, by its permissions and, for an installed app, by
 * the sandbox's read check of that path. Both are asked when the watch is added; a later change of rights does
 * not end it. A folder's events name its entries, which is what listing it tells. */
#include "proc.h"
#include "poll.h"
#include "c3os_syscall.h"
#include "fsnotify.h"
#include "pathbuf.h"

#define L_IN_NONBLOCK   04000
#define L_IN_CLOEXEC    02000000
#define L_IN_EVENTS     0x00000fffu

struct notify { int instance; bool nonblock; };

static long nf_read(void *obj, void *buf, size_t n)
{
    struct notify *s = obj;
    long r;
    poll_begin();
    for (;;) {
        poll_watch(fsn_key(s->instance));
        r = fsn_read(s->instance, buf, n);
        if (r) break;
        if (s->nonblock) { r = -C3_EAGAIN; break; }
        if (task_kill_pending() || signal_pending()) { r = -C3_EINTR; break; }
        poll_sleep(0);
    }
    poll_end();
    return r;
}

static unsigned nf_poll(void *obj)
{
    struct notify *s = obj;
    poll_watch(fsn_key(s->instance));
    return fsn_pending(s->instance) ? POLLIN : 0;
}

static long nf_nonblock(void *obj, bool on)
{
    ((struct notify *)obj)->nonblock = on;
    return 0;
}

static void nf_close(void *obj)
{
    struct notify *s = obj;
    fsn_close(s->instance);
    kfree(s);
}

/* No .ref: an instance stays in its process */
static const struct fdops notify_ops = { .read = nf_read, .close = nf_close, .nonblock = nf_nonblock, .poll = nf_poll,
                                         .records = true };

static long sys_inotify_init1(struct proc *p, const uint64_t *a)
{
    if (a[0] & ~(uint64_t)(L_IN_NONBLOCK | L_IN_CLOEXEC)) return -C3_EINVAL;
    task_nokill_enter();                        /* nobody's until it is in the table */
    long r = -C3_ENOMEM;
    struct notify *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (s) {
        s->nonblock = (a[0] & L_IN_NONBLOCK) != 0;
        s->instance = fsn_open();
        r = s->instance;
        if (r >= 0) {
            r = proc_fd_install(p, &notify_ops, s);
            if (r < 0) fsn_close(s->instance);
            else proc_slot(p, (int)r)->flags = (uint32_t)(a[0] & (L_IN_NONBLOCK | L_IN_CLOEXEC));
        }
        if (r < 0) kfree(s);
    }
    task_nokill_leave();
    return r;
}

static long sys_inotify_add_watch(struct proc *p, const uint64_t *a)
{
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    long r = user_path(p, a[1], abs, PERM_ACC_READ, 0);        /* resolves, and asks the sandbox */
    if (r) return r;
    uint32_t mask = (uint32_t)a[2] & L_IN_EVENTS;
    if (!mask) return -C3_EINVAL;
    struct vstat st;
    r = vfs_stat(abs, &st);
    if (r) return r;
    if (st.type == VT_DEV) return -C3_EINVAL;               /* no events there, and opening one may act on it */
    bool dir = st.type == VT_DIR;
    int probe = dir ? vfs_opendir(abs) : vfs_open(abs, VO_READ);       /* may this user read it? */
    if (probe < 0) return probe;
    vfs_close(probe);
    const struct pfd *f = proc_fd(p, (int)a[0]);            /* last: it is what proc_fd() keeps open */
    if (!f) return -C3_EBADF;
    if (f->ops != &notify_ops) return -C3_EINVAL;
    return fsn_add(((struct notify *)f->obj)->instance, abs, mask, dir);
}

static long sys_inotify_rm_watch(struct proc *p, const uint64_t *a)
{
    const struct pfd *f = proc_fd(p, (int)a[0]);
    if (!f) return -C3_EBADF;
    if (f->ops != &notify_ops) return -C3_EINVAL;
    return fsn_remove(((struct notify *)f->obj)->instance, (int)a[1]);
}

SYSCALL(26, PERM_NONE, sys_inotify_init1);
SYSCALL(27, PERM_NONE, sys_inotify_add_watch);
SYSCALL(28, PERM_NONE, sys_inotify_rm_watch);
