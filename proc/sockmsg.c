/* sendmsg(), recvmsg(), recvmmsg() and sendmmsg() (Linux 211, 212, 243, 269) for every socket family (include/sockfam.h): scattered data, and
 * descriptors sent along with it (SCM_RIGHTS) where the family carries them.
 *
 * A descriptor that travels holds one reference of its object (fdops.ref), as one given to a child does. So only
 * what can be given to a child can be sent, the terminal excepted: files, pipes, eventfd, local sockets.
 *
 * References and messages are only ever held inside a no-kill section that does not wait: waiting is done by the
 * family's wait() with nothing in hand, so a task that is ended there leaves nothing behind. A call that has to
 * wait looks everything up again. */
#include "kernel.h"
#include "proc.h"
#include "sockfam.h"

enum { E_BADF = 9, E_AGAIN = 11, E_NOMEM = 12, E_FAULT = 14, E_INVAL = 22, E_PIPE = 32, E_OPNOTSUPP = 95, E_MSGSIZE = 90,
       E_TOOMANYREFS = 109 };

#define L_MSG_DONTWAIT      0x40
#define L_MSG_CTRUNC        0x08
#define L_MSG_NOSIGNAL      0x4000
#define L_MSG_WAITFORONE    0x10000
#define MMSG_BYTES          (sizeof(struct msghdr_abi) + 8)
#define L_MSG_CMSG_CLOEXEC  0x40000000
#define L_SOL_SOCKET        1
#define L_SCM_RIGHTS        1
#define SCM_MAX             32                  /* descriptors in one message */
#define IOV_MAX_            1024
#define STREAM_STEP         16384u              /* bytes of a stream per step */
#define WHOLE_MAX           65536u              /* bytes of a datagram or seqpacket message */
#define CMSG_ALIGN_(n)      (((n) + 7u) & ~(uint64_t)7)

struct msghdr_abi {
    uint64_t name;
    uint32_t namelen, pad;
    uint64_t iov, iovlen, control, controllen;
    int32_t  flags;
    uint32_t pad2;
};
struct iovec_abi { uint64_t base, len; };
struct cmsg_abi { uint64_t len; int32_t level, type; };

/* The total length of the pieces, or a negative errno */
static long iov_total(struct proc *p, const struct msghdr_abi *h)
{
    uint64_t total = 0;
    if (h->iovlen > IOV_MAX_) return -E_MSGSIZE;
    for (uint64_t i = 0; i < h->iovlen; i++) {
        struct iovec_abi v;
        if (copy_from_user(p, &v, h->iov + i * sizeof(v), sizeof(v))) return -E_FAULT;
        if (v.len > 1u << 30 || (total += v.len) > 1u << 30) return -E_INVAL;
    }
    return (long)total;
}

/* Move n bytes between buf and the pieces, starting `from` bytes into them */
static long iov_copy(struct proc *p, const struct msghdr_abi *h, size_t from, uint8_t *buf, size_t n, bool out)
{
    size_t done = 0;
    for (uint64_t i = 0; i < h->iovlen && done < n; i++) {
        struct iovec_abi v;
        if (copy_from_user(p, &v, h->iov + i * sizeof(v), sizeof(v))) return -E_FAULT;
        if (from >= v.len) { from -= (size_t)v.len; continue; }
        size_t take = (size_t)v.len - from < n - done ? (size_t)v.len - from : n - done;
        if (out ? copy_to_user(p, v.base + from, buf + done, take) : copy_from_user(p, buf + done, v.base + from, take))
            return -E_FAULT;
        done += take;
        from = 0;
    }
    return 0;
}

/* The descriptor numbers of the ancillary data: how many, or a negative errno. SCM_RIGHTS is the only kind. */
static long read_control(struct proc *p, const struct msghdr_abi *h, int *numbers)
{
    unsigned count = 0;
    for (uint64_t at = 0; h->controllen - at >= sizeof(struct cmsg_abi) && at < h->controllen; ) {
        struct cmsg_abi c;
        if (copy_from_user(p, &c, h->control + at, sizeof(c))) return -E_FAULT;
        if (c.len < sizeof(c) || c.len > h->controllen - at || c.level != L_SOL_SOCKET || c.type != L_SCM_RIGHTS)
            return -E_INVAL;
        uint64_t n = (c.len - sizeof(c)) / sizeof(int);
        if (n > SCM_MAX - count) return -E_INVAL;
        if (copy_from_user(p, numbers + count, h->control + at + sizeof(c), n * sizeof(int))) return -E_FAULT;
        count += (unsigned)n;
        if (CMSG_ALIGN_(c.len) >= h->controllen - at) break;
        at += CMSG_ALIGN_(c.len);
    }
    return count;
}

static void drop(const struct pfd *fds, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        if (fds[i].ops->close) fds[i].ops->close(fds[i].obj);
}

/* One reference on each: 0, or a negative errno with none taken.
 *
 * A network socket cannot be sent: it has no fdops.ref (net/net_syscalls.c). If that ever changes, reading and
 * writing one has to ask proc_no_net() as well: today only the socket calls do, so a process without the network
 * that received one could use it with read() and write(). */
static long take(struct proc *p, const int *numbers, unsigned n, struct pfd *fds)
{
    for (unsigned i = 0; i < n; i++) {
        const struct pfd *f = proc_fd(p, numbers[i]);
        long r = !f ? -E_BADF : f->kind == PFD_TTY || !f->ops || !f->ops->ref ? -E_INVAL : 0;
        if (!r && !f->ops->ref(f->obj)) r = -E_TOOMANYREFS;
        if (r) { drop(fds, i); return r; }
        fds[i] = *f;
    }
    return 0;
}

/* Is the object already in the table, or held by a thread? Interrupts masked. */
static bool has(const struct proc *p, const struct pfd *f)
{
    for (int i = 0; i < p->fd_slots; i++) {
        const struct pfd *d = proc_slot(p, i);
        if (d->kind != PFD_FREE && d->ops == f->ops && d->obj == f->obj) return true;
    }
    for (const struct uthread *u = &p->first; u; u = u->next)
        if (u->held.kind != PFD_FREE && u->held.ops == f->ops && u->held.obj == f->obj) return true;
    return false;
}

/* Put a received object into the table: its descriptor, or -EMFILE. The reference that came with it becomes the
 * process's; a process that had the object already keeps its one. */
int proc_fd_receive(struct proc *p, const struct pfd *f, bool cloexec)
{
    irq_state_t mask = arch_irq_save();
    bool had = has(p, f);
    int fd = proc_fd_install(p, f->ops, f->obj);
    if (fd >= 0) {
        proc_slot(p, fd)->kind = f->kind;
        proc_slot(p, fd)->flags = (f->flags & ~PFD_CLOEXEC) | (cloexec ? PFD_CLOEXEC : 0);
    }
    arch_irq_restore(mask);
    if (fd < 0 || had) drop(f, 1);
    return fd;
}

/* The socket, looked up last: proc_fd() keeps one descriptor per thread from being closed, and it is this one */
static long socket_of(struct proc *p, uint64_t fd, const struct sock_family **fam, void **obj)
{
    return sock_lookup(p, (int)fd, fam, obj);
}

static long sys_sendmsg(struct proc *p, const uint64_t *a)
{
    struct msghdr_abi h;
    int numbers[SCM_MAX], flags = (int)a[2];
    uint8_t addr[SOCK_ADDR_MAX];
    const struct sock_family *fam;
    void *obj;
    if (copy_from_user(p, &h, a[1], sizeof(h))) return -E_FAULT;
    long total = iov_total(p, &h), count = total < 0 ? total : read_control(p, &h, numbers);
    if (count < 0) return count;
    long r = socket_of(p, a[0], &fam, &obj);
    if (r) return r;
    if (!fam->send) return -E_OPNOTSUPP;
    if (count && !fam->send_rights) return -E_INVAL;
    bool stream = fam->stream && fam->stream(obj);
    if (!stream && total > (long)WHOLE_MAX) return -E_MSGSIZE;
    if (h.namelen > SOCK_ADDR_MAX) return -E_INVAL;
    if (h.name && h.namelen && copy_from_user(p, addr, h.name, h.namelen)) return -E_FAULT;
    size_t cap = stream && total > (long)STREAM_STEP ? STREAM_STEP : (size_t)total;
    uint8_t *buf = kmalloc(cap ? cap : 1);                  /* the task's: freed with it */
    if (!buf) return -E_NOMEM;
    size_t done = 0;
    bool sent_rights = false;
    do {
        size_t part = (size_t)total - done < cap ? (size_t)total - done : cap;
        if (iov_copy(p, &h, done, buf, part, false)) { r = -E_FAULT; break; }
        if (!count || !fam->send_rights) {            /* no descriptors: as sendto(), also to a name */
            r = fam->send(obj, buf, part, flags, h.name && h.namelen ? addr : NULL, h.name ? h.namelen : 0);
        } else {
            struct pfd fds[SCM_MAX];
            unsigned n = sent_rights ? 0 : (unsigned)count;
            task_nokill_enter();
            r = take(p, numbers, n, fds);
            if (!r) r = socket_of(p, a[0], &fam, &obj);     /* take() used the thread's hold */
            if (!r) {
                /* descriptors to a name (AF_UNIX datagrams) are not offered; an empty name is none, as on Linux */
                r = h.name && h.namelen ? -E_INVAL : fam->send_rights(obj, buf, part, flags, fds, n);
                if (r < 0) drop(fds, n);
                else sent_rights = true;
            }
            task_nokill_leave();
            if (r == -E_AGAIN && !(r = fam->wait(obj, flags, part ? part : 1))) continue;
        }
        if (r < 0) break;
        done += (size_t)r;
        if (done >= (size_t)total || !stream) break;
    } while (1);
    kfree(buf);
    if (!done && r == -E_PIPE && !(flags & L_MSG_NOSIGNAL)) signal_broken_pipe(p);
    return done ? (long)done : r;
}

/* Give the descriptors to the process and describe them in the control buffer; what does not fit is closed */
static long give(struct proc *p, struct msghdr_abi *h, const struct pfd *fds, unsigned n, bool cloexec)
{
    int numbers[SCM_MAX];
    unsigned in = 0;
    while (in < n && (numbers[in] = proc_fd_receive(p, &fds[in], cloexec)) >= 0) in++;
    if (in < n) {                                           /* install() closed the one that did not fit */
        h->flags |= L_MSG_CTRUNC;
        drop(fds + in + 1, n - in - 1);
    }
    if (!in) { h->controllen = 0; return 0; }
    struct cmsg_abi c = { sizeof(c) + in * sizeof(int), L_SOL_SOCKET, L_SCM_RIGHTS };
    if (copy_to_user(p, h->control, &c, sizeof(c)) || copy_to_user(p, h->control + sizeof(c), numbers, in * sizeof(int))) {
        while (in) proc_fd_close(p, numbers[--in]);
        return -E_FAULT;
    }
    uint64_t used = CMSG_ALIGN_(c.len);
    h->controllen = used < h->controllen ? used : h->controllen;
    return 0;
}

/* One message into the msghdr at `umsg` */
static long receive(struct proc *p, uint64_t fd, uint64_t umsg, int flags)
{
    struct msghdr_abi h;
    const struct sock_family *fam;
    void *obj;
    if (copy_from_user(p, &h, umsg, sizeof(h))) return -E_FAULT;
    long total = iov_total(p, &h);
    if (total < 0) return total;
    long r = socket_of(p, fd, &fam, &obj);
    if (r) return r;
    if (!fam->recv) return -E_OPNOTSUPP;
    bool stream = fam->stream && fam->stream(obj);
    size_t cap = stream ? STREAM_STEP : WHOLE_MAX;
    if ((size_t)total < cap) cap = (size_t)total;
    uint8_t *buf = kmalloc(cap ? cap : 1);
    if (!buf) return -E_NOMEM;
    h.flags = 0;
    if (!fam->recv_rights) {
        uint8_t addr[SOCK_ADDR_MAX];
        uint32_t len = 0;
        r = fam->recv(obj, buf, cap, flags, h.name ? addr : NULL, h.name ? &len : NULL);
        if (r >= 0) {
            if (h.name && copy_to_user(p, h.name, addr, h.namelen < len ? h.namelen : len)) r = -E_FAULT;
            h.namelen = len;
            h.controllen = 0;
            if (r > 0 && iov_copy(p, &h, 0, buf, (size_t)r, true)) r = -E_FAULT;
        }
    } else {
        unsigned room = 0;
        if (h.control && h.controllen >= sizeof(struct cmsg_abi) + sizeof(int)) {
            uint64_t fit = (h.controllen - sizeof(struct cmsg_abi)) / sizeof(int);
            room = fit < SCM_MAX ? (unsigned)fit : SCM_MAX;
        }
        for (;;) {
            struct pfd fds[SCM_MAX];
            unsigned n = 0;
            int got = 0;
            uint8_t addr[SOCK_ADDR_MAX];
            uint32_t len = 0;
            task_nokill_enter();                            /* from the message to the table */
            r = fam->recv_rights(obj, buf, cap, flags, fds, room, &n, &got, h.name ? addr : NULL, &len);
            if (r >= 0) {
                h.flags = got;
                bool bad = h.name && len && copy_to_user(p, h.name, addr, h.namelen < len ? h.namelen : len);
                h.namelen = len;
                if (bad || (r > 0 && iov_copy(p, &h, 0, buf, (size_t)r, true))) {
                    drop(fds, n);
                    r = -E_FAULT;
                } else {
                    long e = give(p, &h, fds, n, flags & L_MSG_CMSG_CLOEXEC);
                    if (e) r = e;
                }
            }
            task_nokill_leave();
            if (r != -E_AGAIN || (r = fam->wait(obj, flags, 0))) break;
        }
    }
    if (r >= 0 && copy_to_user(p, umsg, &h, sizeof(h))) r = -E_FAULT;
    kfree(buf);
    return r;
}

static long sys_recvmsg(struct proc *p, const uint64_t *a) { return receive(p, a[0], a[1], (int)a[2]); }

/* recvmmsg(fd, msgvec, vlen, flags, timeout): as many messages as come. With MSG_WAITFORONE only the first is
 * waited for. The timeout is looked at between messages only, as on Linux. */
static long sys_recvmmsg(struct proc *p, const uint64_t *a)
{
    int flags = (int)a[3];
    uint64_t end = 0, vlen = a[2] < IOV_MAX_ ? a[2] : IOV_MAX_;
    if (a[4]) {
        int64_t ts[2];
        if (copy_from_user(p, ts, a[4], sizeof(ts))) return -E_FAULT;
        if (ts[0] < 0 || ts[0] > 1 << 30 || ts[1] < 0 || ts[1] >= 1000000000) return -E_INVAL;
        end = platform_time_us() + (uint64_t)ts[0] * 1000000 + (uint64_t)ts[1] / 1000;
    }
    uint64_t done = 0;
    long r = 0;
    while (done < vlen) {
        uint64_t at = a[1] + done * MMSG_BYTES;             /* a struct mmsghdr: a msghdr and the length */
        r = receive(p, a[0], at, flags & ~L_MSG_WAITFORONE);
        if (r < 0) break;
        uint32_t len = (uint32_t)r;
        if (copy_to_user(p, at + sizeof(struct msghdr_abi), &len, sizeof(len))) { r = -E_FAULT; break; }
        done++;
        if (flags & L_MSG_WAITFORONE) flags |= L_MSG_DONTWAIT;
        if (end && platform_time_us() >= end) break;
    }
    return done ? (long)done : r;
}
/* sendmmsg(fd, msgvec, vlen, flags): one sendmsg() per message, each length written back. It stops at the first
 * error; if a message was sent, the count is the answer, as on Linux. glibc's resolver sends its A and AAAA
 * questions with it and has no other way on ARM64. */
static long sys_sendmmsg(struct proc *p, const uint64_t *a)
{
    uint64_t vlen = a[2] < IOV_MAX_ ? a[2] : IOV_MAX_, done = 0;
    long r = 0;
    while (done < vlen) {
        uint64_t at = a[1] + done * MMSG_BYTES;             /* a struct mmsghdr: a msghdr and the length */
        uint64_t one[3] = { a[0], at, a[3] };
        r = sys_sendmsg(p, one);
        if (r < 0) break;
        uint32_t len = (uint32_t)r;
        if (copy_to_user(p, at + sizeof(struct msghdr_abi), &len, sizeof(len))) { r = -E_FAULT; break; }
        done++;
    }
    return done ? (long)done : r;
}

SYSCALL(211, PERM_NONE, sys_sendmsg);          /* the permission depends on the family: sock_lookup() */
SYSCALL(212, PERM_NONE, sys_recvmsg);
SYSCALL(243, PERM_NONE, sys_recvmmsg);
SYSCALL(269, PERM_NONE, sys_sendmmsg);
