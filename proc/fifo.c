/* Named pipes as programs open them (docs/kernel/syscall-design.md, "Named pipes"). The disk holds only the name
 * (fs/vfs.c); the bytes go through a pipe of kernel/pipe.c that every opener of one file shares, found by the key
 * the VFS gives. It exists while somebody has the file open or waits in open() for the other end. The reader and
 * writer counts of the pipe are the open ends.
 *
 * One vfs_fifo_put() answers each vfs_create_or_fifo(): from the end when it goes, or here when no end was made.
 * open() runs as a no-kill section and looks for itself for what would end it, so a killed task gives the count
 * back before it goes; afterwards the end is in the descriptor table and goes with the process. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "page.h"
#include "pipe.h"
#include "poll.h"
#include "signal.h"

#define FIFO_BYTES  (PIPE_MAX_PAGES * PIPE_PAGE)
#define WAIT_SLICE  50                      /* ms: how soon a waiting open() notices a kill or a signal */
#define L_O_ACCMODE  3
#define L_O_NONBLOCK 04000

struct fifo {
    struct fifo *next;
    struct vfs_fifo key;
    struct pipe *pipe;
    uint32_t reader_opens, writer_opens;    /* ever: open() waits until the count of the other side has moved */
    uint32_t users;                         /* ends and open() calls on it */
    uint32_t waiting;                       /* open() calls asleep on 'partner' */
    sem_t    partner;
};

/* What a descriptor points to */
struct fifo_end {
    struct fifo *fifo;
    uint32_t writers_seen;                  /* writer_opens when no writer was there: no hang-up until one comes */
    uint16_t refs;                          /* processes that hold it */
    bool     reads, writes, nonblock;
};

static struct fifo *fifos;                  /* changed with interrupts masked */

static void *fifo_page(void)
{
    return proc_spare(proc_current()) ? page_alloc(1) : NULL;
}

/* Interrupts masked */
static struct fifo *find(struct vfs_fifo key)
{
    struct fifo *f = fifos;
    while (f && (f->key.dev != key.dev || f->key.ino != key.ino)) f = f->next;
    return f;
}

/* The pipe of this file, made when nobody has it, with one more user. NULL: no memory. */
static struct fifo *fifo_get(struct vfs_fifo key)
{
    irq_state_t s = arch_irq_save();
    struct fifo *f = find(key);
    if (f) f->users++;
    arch_irq_restore(s);
    if (f) return f;

    struct fifo *made = kmalloc_owner(sizeof(*made), OWNER_KERNEL);
    struct pipe *pipe = made ? pipe_new_paged(FIFO_BYTES, fifo_page, page_free) : NULL;
    if (!pipe) { kfree(made); return NULL; }
    pipe_close(pipe, false);                /* a new pipe has one of each end: nobody has this one yet */
    pipe_close(pipe, true);
    memset(made, 0, sizeof(*made));
    made->key = key;
    made->pipe = pipe;
    sem_init(&made->partner, 0);
    s = arch_irq_save();
    f = find(key);                          /* another task may have made it meanwhile */
    if (!f) {
        made->next = fifos;
        fifos = f = made;
        made = NULL;
    }
    f->users++;
    arch_irq_restore(s);
    if (made) { pipe_free(made->pipe); kfree(made); }
    return f;
}

static void fifo_drop(struct fifo *f)
{
    irq_state_t s = arch_irq_save();
    bool last = !--f->users;
    if (last) {
        struct fifo **at = &fifos;
        while (*at != f) at = &(*at)->next;
        *at = f->next;
    }
    arch_irq_restore(s);
    if (last) { pipe_free(f->pipe); kfree(f); }
}

static void end_free(struct fifo_end *e)
{
    struct fifo *f = e->fifo;
    struct vfs_fifo key = f->key;
    if (e->reads) pipe_close(f->pipe, false);
    if (e->writes) pipe_close(f->pipe, true);
    irq_state_t s = arch_irq_save();
    if (!f->pipe->readers && !f->pipe->writers) f->pipe->tail = f->pipe->head;     /* unread bytes go with them */
    arch_irq_restore(s);
    kfree(e);
    fifo_drop(f);
    vfs_fifo_put(key.dev, key.ino);
}

static long end_read(void *obj, void *buf, size_t n)
{
    struct fifo_end *e = obj;
    return e->reads ? pipe_read(e->fifo->pipe, buf, n, e->nonblock) : -C3_EBADF;
}

static long end_write(void *obj, const void *buf, size_t n)
{
    struct fifo_end *e = obj;
    return e->writes ? pipe_write(e->fifo->pipe, buf, n, e->nonblock) : -C3_EBADF;
}

static unsigned end_poll(void *obj)
{
    struct fifo_end *e = obj;
    struct pipe *p = e->fifo->pipe;
    poll_watch(p);
    unsigned r = 0;
    if (e->reads) {
        r = pipe_poll(p, false);
        /* as on Linux: an end of file only once a writer has been and gone */
        if (e->fifo->writer_opens == e->writers_seen) r &= ~(unsigned)POLLHUP;
    }
    if (e->writes) r |= pipe_poll(p, true);
    return r;
}

static bool end_more(void *obj)
{
    struct fifo_end *e = obj;
    return e->reads && pipe_avail(e->fifo->pipe) > 0;
}

static long end_nonblock(void *obj, bool on)
{
    ((struct fifo_end *)obj)->nonblock = on;
    return 0;
}

static bool end_ref(void *obj)
{
    struct fifo_end *e = obj;
    irq_state_t s = arch_irq_save();
    bool ok = e->refs < 0xffff;
    if (ok) e->refs++;
    arch_irq_restore(s);
    return ok;
}

static void end_close(void *obj)
{
    struct fifo_end *e = obj;
    irq_state_t s = arch_irq_save();
    bool last = !--e->refs;
    arch_irq_restore(s);
    if (last) end_free(e);
}

static const struct fdops fifo_ops = { .read = end_read, .write = end_write, .close = end_close,
                                       .nonblock = end_nonblock, .ref = end_ref, .more = end_more, .poll = end_poll };

bool fifo_is(const struct pfd *f) { return f->ops == &fifo_ops; }

int fifo_stat(const struct pfd *f, struct vstat *st, uint64_t *ino)
{
    const struct fifo_end *e = f->obj;
    *ino = e->fifo->key.ino;
    return vfs_fifo_stat(e->fifo->key.dev, e->fifo->key.ino, st);
}

struct vfs_fifo fifo_key(const struct pfd *f) { return ((const struct fifo_end *)f->obj)->fifo->key; }

/* Wait until somebody has opened the other side since 'seen'. 0, or -EINTR. */
static long wait_partner(struct fifo *f, const uint32_t *opens, uint32_t seen)
{
    for (;;) {
        irq_state_t s = arch_irq_save();
        bool came = *opens != seen;
        if (!came) f->waiting++;
        arch_irq_restore(s);
        if (came) return 0;
        sem_wait_timeout(&f->partner, WAIT_SLICE);
        s = arch_irq_save();
        f->waiting--;
        arch_irq_restore(s);
        /* TF_EXIT: another thread ends the process, which a no-kill section holds off */
        if (task_kill_pending() || signal_pending() || (current_task->flags & TF_EXIT)) return -C3_EINTR;
    }
}

/* The end is counted in the pipe; wake who waits for one */
static long open_end(struct fifo_end *e)
{
    struct fifo *f = e->fifo;
    struct pipe *p = f->pipe;
    irq_state_t s = arch_irq_save();
    if (e->writes && !e->reads && e->nonblock && !p->readers) {
        arch_irq_restore(s);
        return -C3_ENXIO;
    }
    if (e->reads) { pipe_open(p, false); p->broken = 0; f->reader_opens++; }
    if (e->writes) { pipe_open(p, true); f->writer_opens++; }
    e->writers_seen = f->writer_opens - (p->writers ? 1 : 0);
    /* what to wait for, taken in the same step: a partner that comes and goes at once is not missed */
    bool alone = (e->reads && !e->writes && !p->writers) || (e->writes && !e->reads && !p->readers);
    const uint32_t *other = e->reads ? &f->writer_opens : &f->reader_opens;
    uint32_t seen = *other;
    for (uint32_t i = 0; i < f->waiting; i++) sem_post(&f->partner);
    arch_irq_restore(s);
    poll_notify(p);
    return alone && !e->nonblock ? wait_partner(f, other, seen) : 0;
}

long fifo_open(struct proc *p, struct vfs_fifo key, int flags)
{
    int acc = flags & L_O_ACCMODE;
    task_nokill_enter();
    long r = acc == L_O_ACCMODE ? -C3_EINVAL : -C3_ENOMEM;
    struct fifo_end *e = r == -C3_ENOMEM ? kmalloc_owner(sizeof(*e), OWNER_KERNEL) : NULL;
    struct fifo *f = e ? fifo_get(key) : NULL;
    if (!f) {
        kfree(e);
        vfs_fifo_put(key.dev, key.ino);
    } else {
        *e = (struct fifo_end){ .fifo = f, .refs = 1, .reads = acc != 1, .writes = acc != 0,
                                .nonblock = (flags & L_O_NONBLOCK) != 0 };
        r = open_end(e);
        if (r == -C3_ENXIO) { e->reads = e->writes = false; }           /* it was not counted */
        if (!r) r = proc_fd_install(p, &fifo_ops, e);
        if (r < 0) end_free(e);
        else proc_slot(p, (int)r)->flags = (uint32_t)flags;
    }
    task_nokill_leave();
    return r;
}
