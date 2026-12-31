/* The queues behind AF_UNIX sockets. What the caller has to do (locking, memory, references) and the limits are
 * in unix_core.h. */
#include "unix_core.h"

enum { E_AGAIN = 11, E_INVAL = 22, E_PIPE = 32, E_MSGSIZE = 90, E_NOBUFS = 105, E_TOOMANYREFS = 109 };

static void append(struct ux_list *l, struct ux_msg *m)
{
    m->next = NULL;
    if (l->tail) l->tail->next = m;
    else l->head = m;
    l->tail = m;
}

struct ux_msg *ux_pop(struct ux_list *l)
{
    struct ux_msg *m = l->head;
    if (!m) return NULL;
    l->head = m->next;
    if (!l->head) l->tail = NULL;
    return m;
}

/* The descriptors of m leave the queue: they are no longer in flight */
static void landed(struct ux_world *w, struct ux_msg *m)
{
    if (m->spent) return;
    m->spent = true;
    w->inflight -= m->nfds;
    for (uint32_t i = 0; i < m->nfds; i++)
        if (m->fds[i].sock) { m->fds[i].sock->inflight--; w->inflight_socks--; }
}

/* Take the first message off the queue of s */
static struct ux_msg *take(struct ux_sock *s)
{
    struct ux_msg *m = ux_pop(&s->queue);
    s->msgs--;
    s->bytes -= m->len - m->done;
    s->world->bytes -= m->len + UX_MSG_COST;
    return m;
}

static void flush(struct ux_world *w, struct ux_sock *s, struct ux_list *dropped)
{
    while (s->queue.head) {
        struct ux_msg *m = take(s);
        landed(w, m);
        append(dropped, m);
    }
}

void ux_init(struct ux_world *w, struct ux_sock *s, int type)
{
    *s = (struct ux_sock){ .refs = 1, .type = (uint8_t)type, .world = w, .next = w->all };
    if (w->all) w->all->prev = s;
    w->all = s;
}

void ux_connect(struct ux_sock *a, struct ux_sock *b)
{
    a->peer = b;
    b->peer = a;
}

void ux_pair(struct ux_world *w, struct ux_sock *a, struct ux_sock *b, int type)
{
    ux_init(w, a, type);
    ux_init(w, b, type);
    ux_connect(a, b);
}

/* May s still send to `to`? */
static bool sending(const struct ux_sock *s, const struct ux_sock *to)
{
    return to && !(s->shut & UX_SHUT_SEND) && !(to->shut & UX_SHUT_RECV);
}

/* Nothing more will come: a datagram socket waits for anybody until it is shut */
static bool ended(const struct ux_sock *s)
{
    if (s->shut & UX_SHUT_RECV) return true;
    return s->type != UX_DGRAM && (!s->peer || (s->peer->shut & UX_SHUT_SEND));
}

/* Are the queues of all sockets together at their budget? Then only an empty one takes more, and little: every
 * sender can still make progress, and a reader that empties its queue is what wakes it. */
static bool spent(const struct ux_world *w)
{
    return w->bytes >= (w->budget ? w->budget : UX_BUDGET);
}

uint32_t ux_room_to(const struct ux_sock *s, const struct ux_sock *to)
{
    if (!sending(s, to) || to->msgs >= UX_QUEUE_MSGS) return 0;
    uint32_t room = UX_QUEUE_BYTES - to->bytes;
    if (!spent(s->world)) return room;
    return to->msgs ? 0 : room < UX_SMALL ? room : UX_SMALL;
}

uint32_t ux_room(const struct ux_sock *s) { return ux_room_to(s, s->peer); }

long ux_send(struct ux_world *w, struct ux_sock *s, struct ux_msg *m) { return ux_send_to(w, s, s->peer, m); }

long ux_send_to(struct ux_world *w, struct ux_sock *s, struct ux_sock *to, struct ux_msg *m)
{
    if (!sending(s, to)) return -E_PIPE;
    if (s->type == UX_STREAM && !m->len) return m->nfds ? -E_INVAL : 0;
    if (m->len > UX_QUEUE_BYTES) return -E_MSGSIZE;
    if (m->nfds > UX_MSG_FDS || m->nfds > UX_INFLIGHT_MAX - w->inflight) return -E_TOOMANYREFS;
    if (to->msgs >= UX_QUEUE_MSGS || m->len > UX_QUEUE_BYTES - to->bytes) return -E_AGAIN;
    if (spent(w)) {
        if (to->msgs) return -E_AGAIN;
        if (m->len > UX_SMALL) return -E_NOBUFS;
    }
    m->done = 0;
    m->spent = false;
    append(&to->queue, m);
    to->msgs++;
    to->bytes += m->len;
    w->bytes += m->len + UX_MSG_COST;
    w->inflight += m->nfds;
    for (uint32_t i = 0; i < m->nfds; i++)
        if (m->fds[i].sock) { m->fds[i].sock->inflight++; w->inflight_socks++; }
    return (long)m->len;
}

static void copy(uint8_t *to, const uint8_t *from, size_t n)
{
    for (size_t i = 0; i < n; i++) to[i] = from[i];
}

/* Hand the descriptors of m over: as many as there is room for leave the message, the others stay in it */
static void deliver(struct ux_world *w, struct ux_msg *m, struct ux_right *fds, uint32_t max_fds, uint32_t *nfds, int *flags)
{
    landed(w, m);
    uint32_t n = m->nfds < max_fds ? m->nfds : max_fds;
    for (uint32_t i = 0; i < n; i++) fds[i] = m->fds[i];
    *nfds = n;
    if (n < m->nfds) *flags |= UX_CTRUNC;
    m->fds += n;                    /* the caller's now; the rest is released with the message */
    m->nfds -= n;
}

long ux_recv(struct ux_world *w, struct ux_sock *s, void *buf, size_t n, bool peek,
             struct ux_right *fds, uint32_t max_fds, uint32_t *nfds, int *flags, struct ux_list *dropped)
{
    *nfds = 0;
    *flags = 0;
    if (!s->queue.head) return ended(s) ? 0 : -E_AGAIN;
    bool packet = s->type != UX_STREAM;
    size_t got = 0;
    struct ux_msg *m = s->queue.head;
    while (m) {
        size_t left = m->len - m->done, part = left < n - got ? left : n - got;
        bool carries = m->nfds && !m->spent, whole = packet || part == left;
        copy((uint8_t *)buf + got, m->data + m->done, part);
        got += part;
        if (packet && part < left) *flags |= UX_TRUNC;
        if (peek) {
            m = m->next;
        } else {
            if (carries) deliver(w, m, fds, max_fds, nfds, flags);
            if (whole) {
                take(s);
                append(dropped, m);             /* with the descriptors that were not delivered */
            } else {
                m->done += (uint32_t)part;
                s->bytes -= (uint32_t)part;
            }
            m = s->queue.head;
        }
        if (packet || carries || got == n) break;
    }
    return (long)got;
}

void ux_shutdown(struct ux_world *w, struct ux_sock *s, int how, struct ux_list *dropped)
{
    s->shut |= (uint8_t)how;
    if (how & UX_SHUT_RECV) flush(w, s, dropped);
}

bool ux_ref(struct ux_sock *s)
{
    if (s->refs == UINT32_MAX) return false;
    s->refs++;
    return true;
}

bool ux_put(struct ux_world *w, struct ux_sock *s, struct ux_list *dropped)
{
    if (--s->refs) return false;
    flush(w, s, dropped);
    if (s->peer) s->peer->peer = NULL;
    if (s->prev) s->prev->next = s->next;
    else w->all = s->next;
    if (s->next) s->next->prev = s->prev;
    return true;
}

/* Reachable: held by something that is not a queue, or queued in a socket that is reachable */
void ux_gc(struct ux_world *w, struct ux_list *dropped)
{
    struct ux_sock *work = NULL;
    for (struct ux_sock *s = w->all; s; s = s->next) {
        s->marked = s->refs > s->inflight;
        if (s->marked) { s->gc_next = work; work = s; }
    }
    while (work) {
        struct ux_sock *s = work;
        work = s->gc_next;
        for (struct ux_msg *m = s->queue.head; m; m = m->next)
            for (uint32_t i = 0; !m->spent && i < m->nfds; i++) {
                struct ux_sock *t = m->fds[i].sock;
                if (t && !t->marked) { t->marked = true; t->gc_next = work; work = t; }
            }
    }
    /* Releasing what is dropped here takes the last references: the caller's ux_put() then frees the sockets */
    for (struct ux_sock *s = w->all; s; s = s->next)
        if (!s->marked) flush(w, s, dropped);
}

unsigned ux_poll(const struct ux_sock *s)
{
    bool end = ended(s);
    unsigned r = 0;
    if (s->queue.head || end) r |= UX_POLLIN;
    if (end) r |= UX_RDHUP;
    if (ux_room(s) || !sending(s, s->peer)) r |= UX_POLLOUT;     /* a send that cannot happen does not wait */
    if ((!s->peer && s->type != UX_DGRAM) || (s->shut == (UX_SHUT_RECV | UX_SHUT_SEND))) r |= UX_POLLHUP;
    return r;
}
