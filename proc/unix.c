/* AF_UNIX for the socket system calls (include/sockfam.h): pairs of local stream and seqpacket sockets, made by
 * socketpair(). The queues are proc/unix_core.c; this file adds what that leaves to its caller: the lock,
 * memory, waiting and telling ppoll().
 *
 * Descriptors in a message hold a reference each (fdops.ref), given back through `orphans` when the message is
 * dropped: closing one may close a socket, which may drop more, so release() works through a list and does not
 * recurse. Sockets that only hold each other are collected (ux_gc) when a socket is closed.
 *
 * One lock for all sockets covers every queue, so a copy of up to CHUNK bytes is made while holding it. A wait
 * never holds it. ux_put() also runs with interrupts masked: unix_poll() takes no lock, it masks interrupts to
 * look at a socket whose peer may be closing on another core.
 *
 * Names: bind() makes a socket file (VT_SOCK), with the permissions and sandbox rules of any file: binding needs
 * the right to write the folder, connecting the right to write the file (as on Linux) and to read it in the
 * sandbox. A bound socket is found by the number of its file. connect() to a listener makes the accepting end
 * at once and queues it (`backlog`); a datagram goes to the socket that holds the name when it is sent. Not
 * offered: abstract names (a 0 first) and autobind. */
#include "kernel.h"
#include "ksync.h"
#include "poll.h"
#include "proc.h"
#include "sockfam.h"
#include "unix_core.h"
#include "vfs.h"
#include "pathbuf.h"

enum { E_DOM = 33, E_AGAIN = 11, E_NOMEM = 12, E_INVAL = 22, E_PIPE = 32, E_PROTONOSUPPORT = 93, E_NOPROTOOPT = 92,
       E_NOBUFS = 105, E_INTR = 4, E_MSGSIZE = 90, E_ACCES = 13, E_PROTOTYPE = 91, E_OPNOTSUPP = 95,
       E_ADDRINUSE = 98, E_ISCONN = 106, E_NOTCONN = 107, E_CONNREFUSED = 111 };

#define L_AF_UNIX       1
#define L_AT_FDCWD      (-100)
#define UN_PATH         108     /* sun_path of struct sockaddr_un */
#define MOST_BACKLOG    128
#define L_MSG_PEEK      0x02
#define L_MSG_DONTWAIT  0x40
#define L_MSG_WAITALL   0x100
#define L_MSG_CTRUNC    0x08
#define L_MSG_TRUNC     0x20
#define L_SOL_SOCKET    1
#define L_SO_TYPE       3
#define L_SO_ERROR      4
#define L_SO_SNDBUF     7
#define L_SO_RCVBUF     8
#define L_SO_RCVTIMEO   20
#define L_SO_SNDTIMEO   21

#define CHUNK           16384   /* bytes of a stream in one message */
/* One socket for each SOCKET_RAM bytes of the machine, within these. What waits in the queues is bounded
 * separately (UX_BUDGET, and UX_SMALL for each socket over it: at most 8 MB of the kernel heap together). */
#define SOCKET_RAM      (128u << 10)
#define FEWEST_SOCKETS  128
#define MOST_SOCKETS    1024

struct usock {
    struct ux_sock core;        /* first: a struct ux_sock of this world is a struct usock */
    bool nonblock;              /* shared by everyone who holds the socket */
    uint32_t wait_ms[2];        /* SO_RCVTIMEO, SO_SNDTIMEO: how long a read or a send waits; 0: as long as it takes */
    bool connected, listening;  /* a stream or seqpacket socket that has a peer or had one; that waits for them */
    uint16_t waiting, most;     /* listening: connections in `backlog`, and room for */
    char *name;                 /* bound, or accepted by a socket bound to it: its path, as given; else NULL */
    uint64_t ino;               /* bound: the number of its file, by which it is found */
    uint64_t to;                /* a datagram socket connected to a name: that file's number */
    struct usock *next;         /* bound: the next of `named`; accepted: the next waiting in the backlog */
    struct usock *backlog;      /* listening: connections not yet accepted, the oldest first */
};

static struct rmutex lock = RMUTEX_INIT;
static struct ux_world world;
static int sockets;             /* changed with the lock held */
static struct ux_list orphans;  /* dropped messages whose descriptors are still to be closed; with the lock held */
static uint8_t releasing[MAX_SLOTS];        /* by task id: that task is in release() */
static const struct sock_family unix_family;
static struct usock *named;     /* the bound sockets, the latest first; with the lock held */

/* A kill waits until the lock is free again */
static void enter(void) { task_nokill_enter(); rmutex_lock(&lock); }
static void leave(void) { rmutex_unlock(&lock); task_nokill_leave(); }

/* With the lock held: what a call dropped joins the list */
static void orphan(struct ux_list *dropped)
{
    struct ux_msg *m;
    while ((m = ux_pop(dropped))) {
        m->next = NULL;
        if (orphans.tail) orphans.tail->next = m;
        else orphans.head = m;
        orphans.tail = m;
    }
}

/* Without the lock: close the descriptors of dropped messages and free them */
static void release(void)
{
    int id = current_task->id;
    if (releasing[id]) return;                  /* called by a close below: the loop picks its messages up */
    task_nokill_enter();
    releasing[id] = 1;
    for (;;) {
        enter();
        struct ux_msg *m = ux_pop(&orphans);
        leave();
        if (!m) break;
        for (uint32_t i = 0; i < m->nfds; i++) {
            const struct fdops *ops = m->fds[i].ops;
            if (ops->close) ops->close(m->fds[i].obj);
        }
        kfree(m);
    }
    releasing[id] = 0;
    task_nokill_leave();
}

static int most_sockets(void)
{
    uint64_t n = platform_ram_bytes() / SOCKET_RAM;
    return n > MOST_SOCKETS ? MOST_SOCKETS : n < FEWEST_SOCKETS ? FEWEST_SOCKETS : (int)n;
}

static long unix_pair(int type, int protocol, void **a, void **b)
{
    if (type != UX_STREAM && type != UX_DGRAM && type != UX_SEQPACKET) return -E_PROTONOSUPPORT;
    if (protocol && protocol != L_AF_UNIX) return -E_PROTONOSUPPORT;
    struct usock *x = kmalloc_owner(sizeof(*x), OWNER_KERNEL), *y = kmalloc_owner(sizeof(*y), OWNER_KERNEL);
    long r = -E_NOMEM;
    enter();
    if (x && y && sockets + 2 > most_sockets()) r = -E_NOBUFS;
    else if (x && y) {
        *x = *y = (struct usock){ .connected = true };
        ux_pair(&world, &x->core, &y->core, type);
        sockets += 2;
        r = 0;
    }
    leave();
    if (r) { kfree(x); kfree(y); return r; }
    *a = x;
    *b = y;
    return 0;
}

static long unix_create(int type, int protocol, void **obj)
{
    if (type != UX_STREAM && type != UX_DGRAM && type != UX_SEQPACKET) return -E_PROTONOSUPPORT;
    if (protocol && protocol != L_AF_UNIX) return -E_PROTONOSUPPORT;
    struct usock *s = kmalloc_owner(sizeof(*s), OWNER_KERNEL);
    if (!s) return -E_NOMEM;
    long r = 0;
    enter();
    if (sockets + 1 > most_sockets()) r = -E_NOBUFS;
    else {
        *s = (struct usock){ 0 };
        ux_init(&world, &s->core, type);
        sockets++;
    }
    leave();
    if (r) kfree(s);
    else *obj = s;
    return r;
}

/* With the lock held: the socket bound to that file, or NULL */
static struct usock *named_at(uint64_t ino)
{
    struct usock *s = named;
    while (s && s->ino != ino) s = s->next;
    return s;
}

/* With the lock held: a socket that is closed for good leaves the names, and its waiting connections end */
static void forget(struct usock *s, struct ux_list *dropped)
{
    for (struct usock **at = &named; s->ino && *at; at = &(*at)->next)
        if (*at == s) { *at = s->next; break; }
    for (struct usock *c; (c = s->backlog); ) {
        s->backlog = c->next;
        struct ux_sock *peer = c->core.peer;
        ux_put(&world, &c->core, dropped);
        sockets--;
        if (peer) poll_notify(peer);
        kfree(c->name);
        kfree(c);
    }
}

/* Never waits for anyone but the holder of the lock: the collector of dead tasks closes sockets too */
static void unix_close(void *obj)
{
    struct usock *s = obj;
    struct ux_list dropped = { 0 };
    enter();
    irq_state_t f = arch_irq_save();
    struct ux_sock *peer = s->core.peer;
    bool last = ux_put(&world, &s->core, &dropped);
    arch_irq_restore(f);
    if (last) { sockets--; forget(s, &dropped); }
    orphan(&dropped);
    if (world.inflight_socks) {            /* else nothing can be held by queues alone */
        ux_gc(&world, &dropped);
        orphan(&dropped);
    }
    leave();
    if (last) {
        kfree(s->name);
        kfree(s);
        if (peer) poll_notify(peer);
    }
    release();
}

static bool unix_ref(void *obj)
{
    enter();
    bool ok = ux_ref(&((struct usock *)obj)->core);
    leave();
    return ok;
}

/* The path of a struct sockaddr_un, ended with a 0 */
static long path_of(const void *addr, uint32_t len, char *path)
{
    const char *a = addr;
    uint16_t family;
    memcpy(&family, a, sizeof(family));
    size_t n = len > 2 ? len - 2 : 0;
    if (n > UN_PATH) n = UN_PATH;
    if (family != L_AF_UNIX || !n || !a[2]) return -E_INVAL;     /* no name, or an abstract one */
    memcpy(path, a + 2, n);
    path[n] = 0;
    return 0;
}

/* A struct sockaddr_un with that name; NULL: the family alone, as Linux answers for a socket without one */
static void put_name(void *addr, uint32_t *len, const char *name)
{
    uint16_t family = L_AF_UNIX;
    size_t n = name ? strlen(name) + 1 : 0;
    memcpy(addr, &family, sizeof(family));
    if (n) memcpy((char *)addr + 2, name, n);
    *len = (uint32_t)(2 + n);
}

/* The socket file at that address, which the caller may write to: its number, or a negative errno */
static long find_file(const void *addr, uint32_t len, uint64_t *ino)
{
    char path[UN_PATH + 1];
    long r = path_of(addr, len, path);
    if (r) return r;
    PATH_BUF(abs);
    if (!abs) return -E_NOMEM;
    struct vstat st;
    r = kernel_path_at(current_task->proc, L_AT_FDCWD, path, abs, PERM_ACC_READ, 0);
    if (!r) r = vfs_stat_ino(abs, &st, ino);
    vfs_names_release();
    if (r) return r;
    if (st.type != VT_SOCK) return -E_CONNREFUSED;
    const struct task *t = current_task;
    int shift = t->uid == st.uid ? 6 : t->gid == st.gid ? 3 : 0;
    return !t->uid || (st.mode >> shift) & 2 ? 0 : -E_ACCES;
}

/* Waiting for room at a name or in a backlog, which nobody announces: a short sleep, and the caller looks again */
static long nap(struct usock *s, int flags)
{
    if (s->nonblock || (flags & L_MSG_DONTWAIT)) return -E_AGAIN;
    if (task_kill_pending() || signal_pending()) return -E_INTR;
    task_sleep(2);
    return 0;
}

/* Queue up to n bytes, and nfds descriptors with them, as one message: what was queued, or a negative errno.
 * Never waits. */
static long send_one(struct usock *s, const void *data, size_t n, const struct pfd *fds, unsigned nfds, uint64_t to)
{
    bool stream = s->core.type == UX_STREAM;
    long r;
    struct ux_sock *peer = NULL;
    enter();
    struct usock *named_to = to ? named_at(to) : NULL;
    struct ux_sock *target = to ? &named_to->core : s->core.peer;
    size_t from = s->name && s->core.type == UX_DGRAM ? strlen(s->name) + 1 : 0;     /* for recvfrom() */
    if (to && (!named_to || named_to->core.type != UX_DGRAM)) { leave(); return -E_CONNREFUSED; }
    if (stream) {
        uint32_t room = ux_room(&s->core);
        if (n > CHUNK) n = CHUNK;
        if (n > room && room) n = room;
    }
    struct ux_msg *m = NULL;
    if (n <= UX_QUEUE_BYTES) m = kmalloc_owner(sizeof(*m) + nfds * sizeof(struct ux_right) + n + from, OWNER_KERNEL);
    if (!m) r = n > UX_QUEUE_BYTES ? -E_MSGSIZE : -E_NOMEM;
    else {
        struct ux_right *right = (struct ux_right *)(m + 1);
        uint8_t *bytes = (uint8_t *)(right + nfds);
        memcpy(bytes, data, n);
        for (unsigned i = 0; i < nfds; i++) {
            struct usock *passed = sock_object(&fds[i], &unix_family);
            right[i] = (struct ux_right){ .obj = fds[i].obj, .ops = fds[i].ops, .flags = fds[i].flags,
                                          .kind = fds[i].kind, .sock = passed ? &passed->core : NULL };
        }
        *m = (struct ux_msg){ .len = (uint32_t)n, .nfds = nfds, .fds = right, .data = bytes,
                              .from = from ? memcpy(bytes + n, s->name, from) : NULL };
        r = ux_send_to(&world, &s->core, target, m);
        if (r > 0 || (!r && !stream)) peer = target;            /* queued: the other end owns it */
        else kfree(m);
    }
    leave();
    if (peer) poll_notify(peer);
    return r;
}

/* One look at the queue: what ux_recv() said. Descriptors that are not asked for (max 0) are closed. */
static long recv_one(struct usock *s, void *data, size_t n, bool peek, struct ux_right *fds, uint32_t max,
                     uint32_t *nfds, int *got_flags, void *addr, uint32_t *len)
{
    struct ux_list dropped = { 0 };
    enter();
    if (addr) {
        const struct ux_msg *m = s->core.queue.head;
        if (s->core.type == UX_DGRAM) put_name(addr, len, m ? m->from : NULL);
        else *len = 0;                          /* a stream's sender is its peer: no address given */
    }
    long r = ux_recv(&world, &s->core, data, n, peek, fds, max, nfds, got_flags, &dropped);
    struct ux_sock *peer = !peek && (r > 0 || dropped.head) ? s->core.peer : NULL;     /* room for a sender */
    orphan(&dropped);
    leave();
    if (peer) poll_notify(peer);
    release();
    return r;
}

/* Is there room for `write` bytes (or is sending over), or, for 0, something to read? */
static bool ready(struct usock *s, size_t write)
{
    if (s->listening) return !write && s->backlog;
    irq_state_t f = arch_irq_save();
    unsigned r = ux_poll(&s->core);
    uint32_t room = ux_room(&s->core);
    /* A message that does not fit is tried again once the other queue is empty: the send then says why not */
    bool ok = !write ? (r & UX_POLLIN) != 0
            : (r & UX_POLLOUT) && (s->core.type == UX_STREAM || !room || room >= write || !s->core.peer->msgs);
    arch_irq_restore(f);
    return ok;
}

/* The caller holds nothing while it sleeps here: it may be ended */
static long unix_wait(void *obj, int flags, size_t write)
{
    struct usock *s = obj;
    long r = 0;
    poll_begin();
    poll_watch(s);
    if (!ready(s, write)) {
        if (s->nonblock || (flags & L_MSG_DONTWAIT)) r = -E_AGAIN;
        else if (task_kill_pending() || signal_pending()) r = -E_INTR;
        else {
            uint32_t ms = s->wait_ms[write != 0], start = ticks;
            poll_sleep(ms);
            if (ms && ticks - start >= ms && !ready(s, write)) r = -E_AGAIN;
        }
    }
    poll_end();
    return r;
}

/* A stream takes all of it, waiting for room, unless it must not wait; a seqpacket message goes whole */
static long unix_send(void *obj, const void *data, size_t n, int flags, const void *addr, uint32_t len)
{
    struct usock *s = obj;
    size_t done = 0;
    long r;
    uint64_t to = s->to;
    if (s->core.type != UX_DGRAM) {
        if (!s->connected) return addr ? -E_OPNOTSUPP : -E_NOTCONN;
        if (addr) return -E_ISCONN;
    } else if (addr && (r = find_file(addr, len, &to))) {
        return r;
    } else if (!to && !s->core.peer) {
        return -E_NOTCONN;
    }
    for (;;) {
        r = send_one(obj, (const uint8_t *)data + done, n - done, NULL, 0, to);
        if (r >= 0) {
            done += (size_t)r;
            if (done >= n) break;
        } else if (r != -E_AGAIN || (r = to ? nap(s, flags) : unix_wait(obj, flags, n - done ? n - done : 1))) {
            break;
        }
    }
    return done ? (long)done : r;
}

static long unix_recv(void *obj, void *data, size_t n, int flags, void *addr, uint32_t *len)
{
    struct usock *s = obj;
    bool peek = flags & L_MSG_PEEK, all = (flags & L_MSG_WAITALL) && s->core.type == UX_STREAM && !peek;
    size_t done = 0;
    uint32_t nfds;
    int got_flags;
    long r;
    if (s->core.type != UX_DGRAM && !s->connected) return -E_NOTCONN;
    if (!n && s->core.type == UX_STREAM) return 0;
    for (;;) {
        r = recv_one(s, (uint8_t *)data + done, n - done, peek, NULL, 0, &nfds, &got_flags, addr, len);
        if (r >= 0) {
            done += (size_t)r;
            if (!all || !r || done >= n) break;
        } else if (r != -E_AGAIN || (r = unix_wait(obj, flags, 0))) {
            break;
        }
    }
    return done ? (long)done : r;
}

static long unix_send_rights(void *obj, const void *data, size_t n, int flags, const struct pfd *fds, unsigned nfds)
{
    struct usock *s = obj;
    if (!n && s->core.type == UX_STREAM) return nfds ? -E_INVAL : 0;
    if (s->core.type != UX_DGRAM && !s->connected) return -E_NOTCONN;
    return send_one(s, data, n, fds, nfds, s->to);
}

static long unix_recv_rights(void *obj, void *data, size_t n, int flags, struct pfd *fds, unsigned max, unsigned *nfds,
                             int *msg_flags, void *addr, uint32_t *len)
{
    struct ux_right right[UX_MSG_FDS];
    uint32_t got = 0;
    int cut = 0;
    *nfds = 0;
    *msg_flags = 0;
    long r = recv_one(obj, data, n, flags & L_MSG_PEEK, right, max < UX_MSG_FDS ? max : UX_MSG_FDS, &got, &cut,
                      addr, len);
    if (r < 0) return r;
    for (uint32_t i = 0; i < got; i++)
        fds[i] = (struct pfd){ right[i].ops, right[i].obj, right[i].kind, right[i].flags };
    *nfds = got;
    *msg_flags = (cut & UX_TRUNC ? L_MSG_TRUNC : 0) | (cut & UX_CTRUNC ? L_MSG_CTRUNC : 0);
    return r;
}

static long unix_shutdown(void *obj, int how)
{
    struct usock *s = obj;
    struct ux_list dropped = { 0 };
    enter();
    ux_shutdown(&world, &s->core, how == 0 ? UX_SHUT_RECV : how == 1 ? UX_SHUT_SEND : UX_SHUT_RECV | UX_SHUT_SEND,
                &dropped);
    struct ux_sock *peer = s->core.peer;
    orphan(&dropped);
    leave();
    release();
    poll_notify(s);
    if (peer) poll_notify(peer);
    return 0;
}

static long unix_name(void *obj, bool peer, void *addr, uint32_t *len)
{
    struct usock *s = obj, *t = s;
    long r = 0;
    enter();
    if (peer) t = s->to ? named_at(s->to) : (struct usock *)s->core.peer;
    if (!t) r = -E_NOTCONN;
    else put_name(addr, len, t->name);
    leave();
    return r;
}

static long unix_bind(void *obj, const void *addr, uint32_t len)
{
    struct usock *s = obj;
    char path[UN_PATH + 1];
    long r = path_of(addr, len, path);
    if (r) return r;
    if (s->ino || s->connected || s->to) return -E_INVAL;
    PATH_BUF(abs);
    if (!abs) return -E_NOMEM;
    struct vstat st;
    uint64_t ino = 0;
    r = kernel_path_at(current_task->proc, L_AT_FDCWD, path, abs, PERM_ACC_WRITE, PATH_CREATE | PATH_NOFOLLOW);
    if (!r) r = vfs_mksock(abs, 0777 & ~022u);             /* less the umask, as a file */
    if (!r) r = vfs_stat_ino(abs, &st, &ino);
    vfs_names_release();
    if (r) return r == VE_EXIST ? -E_ADDRINUSE : r;
    char *name = kmalloc_owner(strlen(path) + 1, OWNER_KERNEL);
    if (!name) return -E_NOMEM;
    strcpy(name, path);
    enter();
    if (s->ino) r = -E_INVAL;
    else {
        s->name = name;
        s->ino = ino;
        s->next = named;
        named = s;
        name = NULL;
    }
    leave();
    kfree(name);
    return r;
}

static long unix_listen(void *obj, int backlog)
{
    struct usock *s = obj;
    enter();
    long r = s->core.type == UX_DGRAM ? -E_OPNOTSUPP : !s->ino || s->connected ? -E_INVAL : 0;
    if (!r) {
        s->listening = true;
        s->most = (uint16_t)(backlog < 1 ? 1 : backlog > MOST_BACKLOG ? MOST_BACKLOG : backlog);
    }
    leave();
    return r;
}

/* A stream connects at once: its other end waits in the listener's backlog until it is accepted */
static long unix_connect(void *obj, const void *addr, uint32_t len)
{
    struct usock *s = obj, *l = NULL, *c = NULL;
    uint64_t ino;
    long r = find_file(addr, len, &ino);
    if (r) return r;
    if (s->core.type == UX_DGRAM) {
        enter();
        struct usock *t = named_at(ino);
        r = !t ? -E_CONNREFUSED : t->core.type != UX_DGRAM ? -E_PROTOTYPE : 0;
        if (!r) s->to = ino;
        leave();
        return r;
    }
    char *name = NULL;
    do {
        if (!c && !(c = kmalloc_owner(sizeof(*c), OWNER_KERNEL))) return -E_NOMEM;
        enter();
        l = named_at(ino);
        if (s->connected || s->listening) r = -E_ISCONN;
        else if (!l || !l->listening) r = -E_CONNREFUSED;
        else if (l->core.type != s->core.type) r = -E_PROTOTYPE;
        else if (sockets + 1 > most_sockets()) r = -E_NOBUFS;
        else if (l->waiting >= l->most) r = -E_AGAIN;
        else if (!(name = kmalloc_owner(strlen(l->name) + 1, OWNER_KERNEL))) r = -E_NOMEM;
        else {
            *c = (struct usock){ .connected = true, .name = strcpy(name, l->name) };
            ux_init(&world, &c->core, s->core.type);
            ux_connect(&s->core, &c->core);
            s->connected = true;
            sockets++;
            struct usock **at = &l->backlog;
            while (*at) at = &(*at)->next;
            *at = c;
            l->waiting++;
            poll_notify(l);
            r = 0;
        }
        leave();
    } while (r == -E_AGAIN && !(r = nap(s, 0)) && (r = -E_AGAIN));
    if (r) kfree(c);
    return r;
}

static long unix_accept(void *obj, void **newobj, void *addr, uint32_t *len)
{
    struct usock *s = obj;
    for (;;) {
        enter();
        struct usock *c = s->listening ? s->backlog : NULL;
        bool listening = s->listening;
        if (c) {
            s->backlog = c->next;
            s->waiting--;
            c->next = NULL;
            const struct usock *peer = (const struct usock *)c->core.peer;
            put_name(addr, len, peer ? peer->name : NULL);
        }
        leave();
        if (!listening) return -E_INVAL;
        if (c) {
            *newobj = c;
            return 0;
        }
        long r = unix_wait(obj, 0, 0);
        if (r) return r;
    }
}

static long unix_getsockopt(void *obj, int level, int name, void *value, uint32_t *len)
{
    struct usock *s = obj;
    int v;
    if (level != L_SOL_SOCKET) return -E_NOPROTOOPT;
    if (name == L_SO_RCVTIMEO || name == L_SO_SNDTIMEO) {
        uint32_t ms = s->wait_ms[name == L_SO_SNDTIMEO];
        int64_t tv[2] = { ms / 1000, (int64_t)(ms % 1000) * 1000 };
        if (*len > sizeof(tv)) *len = sizeof(tv);
        memcpy(value, tv, *len);
        return 0;
    }
    if (name == L_SO_TYPE) v = s->core.type;
    else if (name == L_SO_ERROR) v = 0;
    else if (name == L_SO_SNDBUF || name == L_SO_RCVBUF) v = UX_QUEUE_BYTES;
    else return -E_NOPROTOOPT;
    if (*len > sizeof(v)) *len = sizeof(v);
    memcpy(value, &v, *len);
    return 0;
}

/* The buffers have one size: asking for another is accepted and changes nothing. A time to wait is a timeval. */
static long unix_setsockopt(void *obj, int level, int name, const void *value, uint32_t len)
{
    if (level == L_SOL_SOCKET && (name == L_SO_RCVTIMEO || name == L_SO_SNDTIMEO)) {
        int64_t tv[2];
        if (len < sizeof(tv)) return -E_INVAL;
        memcpy(tv, value, sizeof(tv));
        if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000) return -E_DOM;
        uint64_t ms = (uint64_t)tv[0] * 1000 + (uint64_t)(tv[1] + 999) / 1000;
        ((struct usock *)obj)->wait_ms[name == L_SO_SNDTIMEO] = ms > 0x7fffffff ? 0x7fffffff : (uint32_t)ms;
        return 0;
    }
    return level == L_SOL_SOCKET && (name == L_SO_SNDBUF || name == L_SO_RCVBUF) ? 0 : -E_NOPROTOOPT;
}

static long unix_nonblock(void *obj, bool on)
{
    ((struct usock *)obj)->nonblock = on;
    return 0;
}

static long unix_pending(void *obj)
{
    struct usock *s = obj;
    enter();
    const struct ux_msg *m = s->core.queue.head;
    long r = s->core.type == UX_STREAM ? (long)s->core.bytes : m ? (long)m->len : 0;
    leave();
    return r;
}

static bool unix_stream(void *obj) { return ((struct usock *)obj)->core.type == UX_STREAM; }

static unsigned unix_poll(void *obj)
{
    poll_watch(obj);
    struct usock *s = obj;
    if (s->listening) return s->backlog ? UX_POLLIN : 0;
    irq_state_t f = arch_irq_save();
    unsigned r = ux_poll(&s->core);
    arch_irq_restore(f);
    return r;
}

static const struct sock_family unix_family = {
    .family = L_AF_UNIX, .local = true, .pair = unix_pair, .create = unix_create, .bind = unix_bind,
    .connect = unix_connect, .listen = unix_listen, .accept = unix_accept, .close = unix_close, .ref = unix_ref,
    .send = unix_send, .recv = unix_recv, .shutdown = unix_shutdown, .name = unix_name,
    .getsockopt = unix_getsockopt, .setsockopt = unix_setsockopt, .nonblock = unix_nonblock,
    .pending = unix_pending, .stream = unix_stream, .poll = unix_poll,
    .send_rights = unix_send_rights, .recv_rights = unix_recv_rights, .wait = unix_wait,
};
SOCK_FAMILY(unix_family);
