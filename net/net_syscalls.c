/* Socket system calls for apps that run as processes (include/proc.h), with Linux numbers and layouts so
 * that a Linux C library works unchanged:
 *   198 socket   200 bind   201 listen   202 accept   203 connect   204 getsockname   205 getpeername
 *   206 sendto   207 recvfrom   208 setsockopt   209 getsockopt   210 shutdown   199 socketpair   242 accept4
 * (all need PERM_NETWORK, except on a socket of a local family, such as AF_UNIX; listen, accept, a raw socket
 * and a datagram bind to a chosen port need PERM_NET_LISTEN as well)
 * and two MeoOS calls:
 *   0x1070 net_info(index, struct net_info *out)           interface status (include/netinfo.h)
 *   0x1071 net_resolve(const char *host, uint32_t *ipv4)   the kernel's DNS resolver; 0 or -ENOENT
 *
 * This file is the generic half: file descriptors, copying to and from the process, argument checks. What
 * a socket does is up to its address family (include/sockfam.h): AF_INET is net/sock_inet.c, other
 * families register themselves the same way. A socket is an ordinary file descriptor: read, write, close
 * and ioctl (FIONBIO, FIONREAD) work on it.
 *
 * ppoll() (proc/poll.c) asks the family through fdops.poll.
 *
 * Not here: 211/212 sendmsg/recvmsg (proc/sockmsg.c), select, getrandom (278 is in proc/syscall.c). */
#include "net.h"
#include "proc.h"
#include "netinfo.h"
#include "sockfam.h"
#include "poll.h"

enum { E_NOENT = 2, E_MFILE = 24, E_ACCES = 13, E_NOMEM = 12, E_FAULT = 14, E_NODEV = 19, E_INVAL = 22, E_NOTTY = 25, E_NOTSOCK = 88,
       E_PIPE = 32, E_MSGSIZE = 90, E_OPNOTSUPP = 95, E_AFNOSUPPORT = 97 };

#define SOCK_TYPE_MASK  0xf
#define SOCK_TYPE_RAW   3
#define L_MSG_NOSIGNAL  0x4000
#define SOCK_NONBLOCK   0x800
#define SOCK_CLOEXEC    0x80000     /* the same value as PFD_CLOEXEC (include/fdops.h) */
#define FIONREAD        0x541B
#define STREAM_CHUNK    16384       /* bytes copied between a process and a stream socket per step */
#define DGRAM_MAX       65536

/* the table: pointers collected by the linker from every SOCK_FAMILY() */
extern const struct sock_family *const __start_sockfam[], *const __stop_sockfam[];

static const struct sock_family *family_of(uint64_t af)
{
    for (const struct sock_family *const *f = __start_sockfam; f < __stop_sockfam; f++)
        if ((uint64_t)(*f)->family == af) return *f;
    return NULL;
}

/* ---- the file descriptor ---- */
struct ksock { const struct sock_family *fam; void *obj; unsigned holders; };     /* holders: processes */

static long ks_read(void *o, void *buf, size_t n)
{
    struct ksock *k = o;
    return k->fam->recv ? k->fam->recv(k->obj, buf, n, 0, NULL, NULL) : -E_OPNOTSUPP;
}
static long ks_write(void *o, const void *buf, size_t n)
{
    struct ksock *k = o;
    return k->fam->send ? k->fam->send(k->obj, buf, n, 0, NULL, 0) : -E_OPNOTSUPP;
}
static long ks_ioctl(void *o, unsigned long req, uint64_t arg, struct proc *p)
{
    struct ksock *k = o;
    int v = 0;
    if (req == FIONREAD && k->fam->pending) {
        long r = k->fam->pending(k->obj);
        if (r < 0) return r;
        v = (int)r;
        return copy_to_user(p, arg, &v, sizeof(v)) ? -E_FAULT : 0;
    }
    return -E_NOTTY;                /* FIONBIO never arrives here: sys_ioctl turns it into ks_nonblock() */
}
static void ks_close(void *o)
{
    struct ksock *k = o;
    irq_state_t f = arch_irq_save();
    bool last = !--k->holders;
    arch_irq_restore(f);
    if (k->fam->close) k->fam->close(k->obj);
    if (last) kfree(k);
}
/* Only for a family that counts its holders itself (ref_ops): close() then reaches it once for each */
static bool ks_ref(void *o)
{
    struct ksock *k = o;
    if (!k->fam->ref(k->obj)) return false;
    irq_state_t f = arch_irq_save();
    k->holders++;
    arch_irq_restore(f);
    return true;
}
static long ks_nonblock(void *o, bool on)
{
    struct ksock *k = o;
    return k->fam->nonblock ? k->fam->nonblock(k->obj, on) : 0;
}
static unsigned ks_poll(void *o)
{
    struct ksock *k = o;
    return k->fam->poll ? k->fam->poll(k->obj) : POLLIN | POLLOUT;
}
static const struct fdops ksock_ops = { .read = ks_read, .write = ks_write, .ioctl = ks_ioctl, .close = ks_close,
                                        .nonblock = ks_nonblock, .poll = ks_poll };
static const struct fdops ref_ops   = { .read = ks_read, .write = ks_write, .ioctl = ks_ioctl, .close = ks_close,
                                        .nonblock = ks_nonblock, .poll = ks_poll, .ref = ks_ref };

/* A new descriptor for a family object; on failure the object is closed */
static long install(struct proc *p, const struct sock_family *fam, void *obj, uint64_t type_flags)
{
    bool nonblock = type_flags & SOCK_NONBLOCK;
    struct ksock *k = kmalloc_owner(sizeof(*k), OWNER_KERNEL);     /* lives as long as the descriptor, not the task */
    if (!k) { if (fam->close) fam->close(obj); return -E_NOMEM; }
    k->fam = fam;
    k->obj = obj;
    k->holders = 1;
    if (nonblock && fam->nonblock) fam->nonblock(obj, true);
    int fd = proc_fd_install(p, fam->ref ? &ref_ops : &ksock_ops, k);
    if (fd < 0) ks_close(k);
    else proc_slot(p, fd)->flags = (uint32_t)(2 | (type_flags & (SOCK_NONBLOCK | SOCK_CLOEXEC)));  /* O_RDWR; F_GETFL, F_GETFD */
    return fd;
}

static struct ksock *ksock_of(struct proc *p, uint64_t fd)
{
    struct pfd *f = proc_fd(p, (int)fd);
    return f && (f->ops == &ksock_ops || f->ops == &ref_ops) ? f->obj : NULL;
}
bool sock_fd_is_inet(const struct pfd *f)
{
    return (f->ops == &ksock_ops || f->ops == &ref_ops) && ((const struct ksock *)f->obj)->fam->family == 2;
}

static long allowed(struct proc *p, const struct sock_family *fam)
{
    if (fam->local) return 0;
    if (proc_no_net(p)) return -E_ACCES;            /* before the sandbox: the user is not asked */
    return p->is_system ? 0 : perm_check(p, PERM_NETWORK);
}
/* Whether p may let others reach it unasked, on top of allowed() */
static long may_listen(struct proc *p, const struct sock_family *fam)
{
    return fam->local ? 0 : perm_check(p, PERM_NET_LISTEN);
}
/* Asked before allowed() by a call that also needs may_listen(): a process that is sure to be refused there
 * must not first make the user answer about the network. */
static long cannot_listen(struct proc *p, const struct sock_family *fam)
{
    return fam->local ? 0 : perm_refused(p, PERM_NET_LISTEN);
}
/* The socket behind a descriptor, if the process may use it: 0, or a negative errno */
static long use(struct proc *p, uint64_t fd, struct ksock **k)
{
    *k = ksock_of(p, fd);
    return *k ? allowed(p, (*k)->fam) : -E_NOTSOCK;
}
long sock_lookup(struct proc *p, int fd, const struct sock_family **fam, void **obj)
{
    struct ksock *k;
    long r = use(p, (uint64_t)fd, &k);
    if (r) return r;
    *fam = k->fam;
    *obj = k->obj;
    return 0;
}
void *sock_object(const struct pfd *f, const struct sock_family *fam)
{
    if (f->ops != &ksock_ops && f->ops != &ref_ops) return NULL;
    struct ksock *k = f->obj;
    return k->fam == fam ? k->obj : NULL;
}
#define SOCK(k, fd, op) struct ksock *k; { long no = use(p, fd, &k); if (no) return no; } if (!k->fam->op) return -E_OPNOTSUPP

/* ---- addresses ---- */
static long addr_in(struct proc *p, uint64_t uaddr, uint64_t len, uint8_t *addr)
{
    if (len < 2 || len > SOCK_ADDR_MAX) return -E_INVAL;
    return copy_from_user(p, addr, uaddr, (size_t)len) ? -E_FAULT : 0;
}

/* Linux: copy as much as the caller has room for, report the full length */
static long addr_out(struct proc *p, const uint8_t *addr, uint32_t len, uint64_t uaddr, uint64_t ulen)
{
    uint32_t room;
    if (!uaddr || !ulen) return 0;
    if (copy_from_user(p, &room, ulen, sizeof(room))) return -E_FAULT;
    if (copy_to_user(p, uaddr, addr, room < len ? room : len)) return -E_FAULT;
    return copy_to_user(p, ulen, &len, sizeof(len)) ? -E_FAULT : 0;
}

/* ---- calls ---- */
static long sys_socket(struct proc *p, const uint64_t *a)
{
    const struct sock_family *fam = family_of(a[0]);
    void *obj = NULL;
    if (!fam || !fam->create) return -E_AFNOSUPPORT;
    int type = (int)(a[1] & SOCK_TYPE_MASK);
    /* a raw socket is given every packet of its protocol that reaches the machine, asked for or not */
    bool raw = type == SOCK_TYPE_RAW;
    long no = raw && !fam->local ? perm_raw_refused(p) : 0;
    if (!no && raw) no = cannot_listen(p, fam);
    if (!no) no = allowed(p, fam);
    if (!no && raw) no = may_listen(p, fam);
    if (no) return no;
    /* One no-kill section from the new socket to its descriptor: a kill that was held off during the call is
     * carried out when a section ends, and a socket that has no descriptor yet would never be closed. */
    task_nokill_enter();
    long r = fam->create(type, (int)a[2], &obj);
    if (r >= 0) r = install(p, fam, obj, a[1]);
    task_nokill_leave();
    return r;
}

/* socketpair(family, type, protocol, int fd[2]) */
static long sys_socketpair(struct proc *p, const uint64_t *a)
{
    const struct sock_family *fam = family_of(a[0]);
    void *obj[2] = { NULL, NULL };
    int fd[2];
    if (!fam) return -E_AFNOSUPPORT;
    long r = allowed(p, fam);
    if (r) return r;
    if (!fam->pair) return -E_OPNOTSUPP;
    task_nokill_enter();                    /* as in sys_socket */
    r = fam->pair((int)(a[1] & SOCK_TYPE_MASK), (int)a[2], &obj[0], &obj[1]);
    if (!r) {
        long first = install(p, fam, obj[0], a[1]);
        long second = -E_MFILE;
        if (first >= 0) second = install(p, fam, obj[1], a[1]);
        else if (fam->close) fam->close(obj[1]);
        fd[0] = (int)first;
        fd[1] = (int)second;
        r = first < 0 ? first : second < 0 ? second : copy_to_user(p, a[3], fd, sizeof(fd)) ? -E_FAULT : 0;
        if (r) {
            if (second >= 0) proc_fd_close(p, (int)second);
            if (first >= 0) proc_fd_close(p, (int)first);
        }
    }
    task_nokill_leave();
    return r;
}

static long bind_or_connect(struct proc *p, const uint64_t *a, bool connect)
{
    uint8_t addr[SOCK_ADDR_MAX];
    struct ksock *k = ksock_of(p, a[0]);
    if (!connect && k && k->fam->bind_listens && !addr_in(p, a[1], a[2], addr) &&
        k->fam->bind_listens(k->obj, addr, (uint32_t)a[2])) {
        long never = cannot_listen(p, k->fam);
        if (never) return never;
    }
    long no = use(p, a[0], &k);
    if (no) return no;
    long (*op)(void *, const void *, uint32_t) = connect ? k->fam->connect : k->fam->bind;
    if (!op) return -E_OPNOTSUPP;
    long r = addr_in(p, a[1], a[2], addr);
    if (!r && !connect && k->fam->bind_listens && k->fam->bind_listens(k->obj, addr, (uint32_t)a[2]))
        r = may_listen(p, k->fam);
    return r ? r : op(k->obj, addr, (uint32_t)a[2]);
}
static long sys_bind(struct proc *p, const uint64_t *a)    { return bind_or_connect(p, a, false); }
static long sys_connect(struct proc *p, const uint64_t *a) { return bind_or_connect(p, a, true); }

/* cannot_listen() of the socket behind a descriptor, for listen and accept */
static long fd_cannot_listen(struct proc *p, uint64_t fd)
{
    struct ksock *k = ksock_of(p, fd);
    return k ? cannot_listen(p, k->fam) : 0;
}

static long sys_listen(struct proc *p, const uint64_t *a)
{
    long never = fd_cannot_listen(p, a[0]);
    if (never) return never;
    SOCK(k, a[0], listen);
    long no = may_listen(p, k->fam);
    if (no) return no;
    return k->fam->listen(k->obj, (int)a[1]);
}

/* accept4(fd, addr, addrlen, flags); accept() is the same without the flags */
static long accept_with(struct proc *p, const uint64_t *a, uint64_t type_flags)
{
    uint8_t addr[SOCK_ADDR_MAX];
    uint32_t len = 0;
    void *obj = NULL;
    long never = fd_cannot_listen(p, a[0]);
    if (never) return never;
    SOCK(k, a[0], accept);
    long no = may_listen(p, k->fam);        /* also for a listening socket the process did not open itself */
    if (no) return no;
    task_nokill_enter();            /* as in sys_socket: the connection gets its descriptor before a kill can strike */
    long r = k->fam->accept(k->obj, &obj, addr, &len);
    if (r >= 0) {
        r = addr_out(p, addr, len, a[1], a[2]);
        if (r) { if (k->fam->close) k->fam->close(obj); }
        else r = install(p, k->fam, obj, type_flags);
    }
    task_nokill_leave();
    return r;
}

static long sys_accept(struct proc *p, const uint64_t *a) { return accept_with(p, a, 0); }
static long sys_accept4(struct proc *p, const uint64_t *a)
{
    return a[3] & ~(uint64_t)(SOCK_NONBLOCK | SOCK_CLOEXEC) ? -E_INVAL : accept_with(p, a, a[3]);
}

static long name_of(struct proc *p, const uint64_t *a, bool peer)
{
    uint8_t addr[SOCK_ADDR_MAX];
    uint32_t len = 0;
    SOCK(k, a[0], name);
    long r = k->fam->name(k->obj, peer, addr, &len);
    return r < 0 ? r : addr_out(p, addr, len, a[1], a[2]);
}
static long sys_getsockname(struct proc *p, const uint64_t *a) { return name_of(p, a, false); }
static long sys_getpeername(struct proc *p, const uint64_t *a) { return name_of(p, a, true); }

/* sendto(fd, buf, len, flags, addr, addrlen): a datagram goes out whole, a stream in pieces */
static long sys_sendto(struct proc *p, const uint64_t *a)
{
    uint8_t addr[SOCK_ADDR_MAX];
    SOCK(k, a[0], send);
    uint64_t len = a[2], done = 0;
    bool stream = k->fam->stream && k->fam->stream(k->obj);
    if (a[4]) { long r = addr_in(p, a[4], a[5], addr); if (r) return r; }
    if (!stream && len > DGRAM_MAX) return -E_MSGSIZE;
    size_t cap = stream ? (len < STREAM_CHUNK ? (size_t)len : STREAM_CHUNK) : (size_t)len;
    uint8_t *buf = kmalloc(cap ? cap : 1);
    if (!buf) return -E_NOMEM;
    long result = 0;
    do {
        size_t take = len - done < cap ? (size_t)(len - done) : cap;
        if (copy_from_user(p, buf, a[1] + done, take)) { result = -E_FAULT; break; }
        long n = k->fam->send(k->obj, buf, take, (int)a[3], a[4] ? addr : NULL, a[4] ? (uint32_t)a[5] : 0);
        if (n < 0) { result = n; break; }
        done += (uint64_t)n;
        if ((size_t)n < take) break;
    } while (stream && done < len);
    kfree(buf);
    if (!done && result == -E_PIPE && !(a[3] & L_MSG_NOSIGNAL)) signal_broken_pipe(p);
    return done ? (long)done : result;
}

/* recvfrom(fd, buf, len, flags, addr, addrlen) */
static long sys_recvfrom(struct proc *p, const uint64_t *a)
{
    uint8_t addr[SOCK_ADDR_MAX];
    uint32_t alen = 0;
    SOCK(k, a[0], recv);
    bool stream = k->fam->stream && k->fam->stream(k->obj);
    size_t cap = a[2] < (stream ? STREAM_CHUNK : DGRAM_MAX) ? (size_t)a[2] : (stream ? STREAM_CHUNK : DGRAM_MAX);
    uint8_t *buf = kmalloc(cap ? cap : 1);
    if (!buf) return -E_NOMEM;
    long r = k->fam->recv(k->obj, buf, cap, (int)a[3], a[4] ? addr : NULL, a[4] ? &alen : NULL);
    if (r > 0 && copy_to_user(p, a[1], buf, (size_t)r)) r = -E_FAULT;
    kfree(buf);
    if (r >= 0 && a[4]) { long e = addr_out(p, addr, alen, a[4], a[5]); if (e) return e; }
    return r;
}

static long sys_setsockopt(struct proc *p, const uint64_t *a)
{
    uint8_t val[64];
    SOCK(k, a[0], setsockopt);
    if (a[4] > sizeof(val)) return -E_INVAL;
    if (a[4] && copy_from_user(p, val, a[3], (size_t)a[4])) return -E_FAULT;
    return k->fam->setsockopt(k->obj, (int)a[1], (int)a[2], val, (uint32_t)a[4]);
}

static long sys_getsockopt(struct proc *p, const uint64_t *a)
{
    uint8_t val[64] = { 0 };            /* copied to the process: no kernel stack bytes behind the option's value */
    uint32_t len;
    SOCK(k, a[0], getsockopt);
    if (copy_from_user(p, &len, a[4], sizeof(len))) return -E_FAULT;
    if (len > sizeof(val)) len = sizeof(val);
    long r = k->fam->getsockopt(k->obj, (int)a[1], (int)a[2], val, &len);
    if (r < 0) return r;
    if (len > sizeof(val)) len = sizeof(val);
    return copy_to_user(p, a[3], val, len) || copy_to_user(p, a[4], &len, sizeof(len)) ? -E_FAULT : 0;
}

static long sys_shutdown(struct proc *p, const uint64_t *a)
{
    SOCK(k, a[0], shutdown);
    return a[1] > 2 ? -E_INVAL : k->fam->shutdown(k->obj, (int)a[1]);
}

static long sys_net_info(struct proc *p, const uint64_t *a)
{
    struct net_info info;
    if (net_info((int)a[0], &info) != 0) return -E_NODEV;
    return copy_to_user(p, a[1], &info, sizeof(info)) ? -E_FAULT : 0;
}

static long sys_net_resolve(struct proc *p, const uint64_t *a)
{
    char host[128];
    uint32_t addr;
    long n = strncpy_from_user(p, host, a[0], sizeof(host));
    if (n < 0) return n;
    if (!net_resolve(host, &addr)) return -E_NOENT;
    return copy_to_user(p, a[1], &addr, sizeof(addr)) ? -E_FAULT : 0;
}

SYSCALL(198, PERM_NONE, sys_socket);          /* the permission depends on the family: allowed() */
SYSCALL(199, PERM_NONE, sys_socketpair);
SYSCALL(200, PERM_NONE, sys_bind);
SYSCALL(201, PERM_NONE, sys_listen);
SYSCALL(202, PERM_NONE, sys_accept);
SYSCALL(203, PERM_NONE, sys_connect);
SYSCALL(204, PERM_NONE, sys_getsockname);
SYSCALL(205, PERM_NONE, sys_getpeername);
SYSCALL(206, PERM_NONE, sys_sendto);
SYSCALL(207, PERM_NONE, sys_recvfrom);
SYSCALL(208, PERM_NONE, sys_setsockopt);
SYSCALL(209, PERM_NONE, sys_getsockopt);
SYSCALL(210, PERM_NONE, sys_shutdown);
SYSCALL(242, PERM_NONE, sys_accept4);
SYSCALL(0x1070, PERM_NETWORK, sys_net_info);
SYSCALL(0x1071, PERM_NETWORK, sys_net_resolve);
