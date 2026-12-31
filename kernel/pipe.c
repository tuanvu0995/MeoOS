/* A bounded byte pipe (include/pipe.h). The counters and the data change together with interrupts masked, for
 * one piece of at most a page at a time. Who has to wait sleeps until the pipe announces a change (poll_notify)
 * or a signal comes: no time slices, so a waiting task costs nothing. */
#include "pipe.h"
#include "poll.h"
#include "signal.h"
#include "c3os_syscall.h"

#define NOKILL_SLICE 100            /* ms: a kill that is postponed wakes nobody, so such a waiter looks itself */

/* Until something about the pipe changes. writer: it waits for room, else for data. */
static void wait_change(struct pipe *p, bool writer)
{
    poll_begin();
    poll_watch(p);                  /* first, then the look: no change is lost between */
    irq_state_t f = arch_irq_save();
    bool still = writer ? p->readers && p->head - p->tail == p->size : p->writers && p->head == p->tail;
    arch_irq_restore(f);
    if (still) poll_sleep(current_task->nokill ? NOKILL_SLICE : 0);
    poll_end();
}

/* Is the waiting task being ended, or is there a signal for it? */
static bool given_up(void)
{
    return signal_pending() || task_kill_pending() || (current_task->flags & TF_EXIT);
}

static struct pipe *make(uint32_t size, size_t extra)
{
    struct pipe *p = kmalloc_owner(sizeof(*p) + extra, OWNER_KERNEL);
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->size = size;
    p->readers = p->writers = 1;
    return p;
}

struct pipe *pipe_new(uint32_t size)
{
    struct pipe *p = make(size, size);
    if (p) p->page[0] = (char *)(p + 1);
    return p;
}

struct pipe *pipe_new_paged(uint32_t size, void *(*alloc_page)(void), void (*free_page)(void *))
{
    struct pipe *p = make(size, 0);
    if (!p) return NULL;
    p->free_page = free_page;
    for (uint32_t i = 0; i < size / PIPE_PAGE; i++)
        if (!(p->page[i] = alloc_page())) { pipe_free(p); return NULL; }
    return p;
}

void pipe_free(struct pipe *p)
{
    if (!p) return;
    for (int i = 0; p->free_page && i < PIPE_MAX_PAGES; i++)
        if (p->page[i]) p->free_page(p->page[i]);
    kfree(p);
}

/* Where byte 'at' of the stream lives, and how many bytes follow it in one piece */
static char *piece(const struct pipe *p, uint32_t at, uint32_t *len)
{
    uint32_t off = at & (p->size - 1), in_page = off % PIPE_PAGE;
    uint32_t to_end = p->size - off, to_page = PIPE_PAGE - in_page;
    *len = to_end < to_page ? to_end : to_page;
    return p->page[off / PIPE_PAGE] + in_page;
}

void pipe_open(struct pipe *p, bool writer)
{
    irq_state_t f = arch_irq_save();
    if (writer) p->writers++;
    else p->readers++;
    arch_irq_restore(f);
}

bool pipe_close(struct pipe *p, bool writer)
{
    irq_state_t f = arch_irq_save();
    if (writer) p->writers--;
    else if (!--p->readers) p->broken = 1;
    bool nobody = !p->readers && !p->writers;
    arch_irq_restore(f);
    poll_notify(p);                 /* the address only: the other side may have freed the pipe by now */
    return nobody;
}

/* Both directions copy piece by piece, with interrupts on in between, and wake the other side once per call:
 * only for a change it may be waiting for (empty to not empty, full to not full), so that no wake-ups pile up. */
long pipe_read(struct pipe *p, void *buf, size_t n, bool nonblock)
{
    char *out = buf;
    size_t done = 0;
    bool was_full = false;
    if (!n) return 0;
    for (;;) {
        irq_state_t f = arch_irq_save();
        uint32_t used = p->head - p->tail;
        if (used && done < n) {
            uint32_t len, k;
            const char *from = piece(p, p->tail, &len);
            k = used < len ? used : len;
            if (n - done < k) k = (uint32_t)(n - done);
            memcpy(out + done, from, k);
            was_full |= used == p->size;
            p->tail += k;
            done += k;
            arch_irq_restore(f);
            continue;
        }
        bool end = !p->writers;
        arch_irq_restore(f);
        if (done && was_full) poll_notify(p);
        if (done || end) return (long)done;
        if (nonblock) return -C3_EAGAIN;
        if (given_up()) return -C3_EINTR;
        wait_change(p, false);
    }
}

long pipe_write(struct pipe *p, const void *buf, size_t n, bool nonblock)
{
    const char *in = buf;
    size_t done = 0;
    bool wake = false;                  /* data went into an empty pipe and the reader has not been told */
    while (done < n) {
        irq_state_t f = arch_irq_save();
        uint32_t used = p->head - p->tail, room = p->size - used;
        if (p->readers && room) {
            uint32_t len, k;
            char *to = piece(p, p->head, &len);
            k = room < len ? room : len;
            if (n - done < k) k = (uint32_t)(n - done);
            memcpy(to, in + done, k);
            wake |= !used;
            p->head += k;
            done += k;
            arch_irq_restore(f);
            continue;
        }
        bool broken = !p->readers;
        arch_irq_restore(f);
        if (wake) poll_notify(p);       /* before waiting for room */
        wake = false;
        if (broken) return done ? (long)done : -C3_EPIPE;
        if (nonblock) return done ? (long)done : -C3_EAGAIN;
        if (given_up()) return done ? (long)done : -C3_EINTR;
        wait_change(p, true);
    }
    if (wake) poll_notify(p);
    return (long)done;
}

int pipe_avail(const struct pipe *p)
{
    irq_state_t f = arch_irq_save();
    int n = (int)(p->head - p->tail);
    if (!n && !p->writers) n = 1;
    arch_irq_restore(f);
    return n;
}

unsigned pipe_poll(const struct pipe *p, bool writer)
{
    irq_state_t f = arch_irq_save();
    uint32_t used = p->head - p->tail;
    unsigned r;
    if (writer) r = !p->readers ? POLLOUT | POLLERR : used < p->size ? POLLOUT : 0;
    else r = (used ? POLLIN : 0) | (p->writers ? 0 : POLLHUP);
    arch_irq_restore(f);
    return r;
}
