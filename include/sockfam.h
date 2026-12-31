/* Socket address families behind the socket system calls (net/net_syscalls.c).
 *
 * The Linux socket calls (socket, bind, connect, ... numbers 198 and 200-210) are registered once, in
 * net/net_syscalls.c. That file owns the file descriptor, the permission class and all copying to and from
 * the process; what a socket actually does is decided by its address family, through this table. AF_INET
 * is in net/sock_inet.c (lwIP). Another family, for example AF_UNIX, is added by any other file with
 *
 *     static const struct sock_family unix_family = { .family = 1, .create = ..., ... };
 *     SOCK_FAMILY(unix_family);
 *
 * and nothing else: no edit here or in net_syscalls.c. socket() and socketpair() with a family nobody
 * registered return -EAFNOSUPPORT. A family that is local to the machine (.local) needs no network permission;
 * the calls of every other one do. Those that let others reach the process unasked (listen, accept, a raw
 * socket, a bind for which .bind_listens says so) need the permission for incoming connections as well.
 *
 * Conventions for every operation:
 *   - 'obj' is the family's own object for one socket, made by create() (or accept()).
 *   - results are 0 / a count, or a negative Linux errno;
 *   - addresses are kernel copies of what the process passed, in Linux layout (struct sockaddr_*: a 16-bit
 *     family first), up to SOCK_ADDR_MAX bytes; for output, fill the buffer and set *len to the full size;
 *   - flags, option levels, option names and option values are Linux's, untranslated;
 *   - data buffers are kernel memory; operations may sleep (they run in the calling process's kernel task);
 *   - an operation a family does not have may be NULL: the call then returns -EOPNOTSUPP. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SOCK_ADDR_MAX 128

struct proc;
struct pfd;

struct sock_family {
    int   family;                                       /* Linux AF_* number: AF_UNIX 1, AF_INET 2 */
    long  (*create)(int type, int protocol, void **obj);/* type: SOCK_STREAM 1, SOCK_DGRAM 2, SOCK_RAW 3 (flags removed) */
    void  (*close)(void *obj);                          /* last use of obj; with .ref: one holder less */
    bool  local;                                        /* never leaves the machine: no permission class */
    bool  (*ref)(void *obj);                            /* fdops.ref (fdops.h): one more holder of obj. NULL: the
                                                           socket cannot be given to another process */
    long  (*pair)(int type, int protocol, void **a, void **b);  /* socketpair(): two connected objects */
    long  (*bind)(void *obj, const void *addr, uint32_t len);
    long  (*connect)(void *obj, const void *addr, uint32_t len);
    /* true: binding obj to addr is listening by itself (strangers can then send to it). NULL: never */
    bool  (*bind_listens)(void *obj, const void *addr, uint32_t len);
    long  (*listen)(void *obj, int backlog);
    long  (*accept)(void *obj, void **newobj, void *addr, uint32_t *len);   /* addr: SOCK_ADDR_MAX bytes, never NULL */
    /* addr is NULL for send()/write() and for recv()/read() */
    long  (*send)(void *obj, const void *data, size_t n, int flags, const void *addr, uint32_t len);
    long  (*recv)(void *obj, void *data, size_t n, int flags, void *addr, uint32_t *len);
    long  (*setsockopt)(void *obj, int level, int name, const void *value, uint32_t len);
    long  (*getsockopt)(void *obj, int level, int name, void *value, uint32_t *len);   /* *len: room in, size out */
    /* Descriptors along with data (sendmsg/recvmsg, proc/sockmsg.c). NULL: the family carries none. None of the
     * three below is called for another family's object. send_rights and recv_rights never wait: -EAGAIN.
     * On success send_rights owns the references taken on fds (fdops.ref) and may send less than n of a
     * stream; recv_rights gives its caller up to max descriptors, each with one reference, and the sender's
     * address as recv() does (addr NULL: not wanted). msg_flags: Linux's MSG_TRUNC, MSG_CTRUNC. */
    long  (*send_rights)(void *obj, const void *data, size_t n, int flags, const struct pfd *fds, unsigned nfds);
    long  (*recv_rights)(void *obj, void *data, size_t n, int flags, struct pfd *fds, unsigned max, unsigned *nfds,
                         int *msg_flags, void *addr, uint32_t *len);
    /* After -EAGAIN: sleep until it is worth trying again (0), or say why not (-EAGAIN for a socket or call that
     * does not wait, -EINTR). write: bytes that have to fit, 0 to wait for data */
    long  (*wait)(void *obj, int flags, size_t write);
    long  (*shutdown)(void *obj, int how);              /* 0 read, 1 write, 2 both */
    long  (*name)(void *obj, bool peer, void *addr, uint32_t *len);         /* getsockname / getpeername */
    long  (*nonblock)(void *obj, bool on);              /* SOCK_NONBLOCK, ioctl FIONBIO */
    long  (*pending)(void *obj);                        /* ioctl FIONREAD: bytes that can be read now */
    bool  (*stream)(void *obj);                         /* true: byte stream (large sends are cut into pieces) */
    unsigned (*poll)(void *obj);                        /* fdops.poll (fdops.h): POLL* bits, never sleeps; NULL: always
                                                           ready. Calls poll_watch() with what poll_notify() gets */
};

/* Put a family into the table that net_syscalls.c searches. The struct must be static const. The pointers
 * are collected in the "sockfam" section, which each linker script keeps (soc/<soc>/link.ld). */
#define SOCK_FAMILY(fam) \
    static const struct sock_family *const sockfam_ptr_##fam __attribute__((used, section("sockfam"))) = &fam

/* For other files that add socket calls (net/net_syscalls.c). The socket behind a descriptor of p, if p may use
 * it: 0, or -ENOTSOCK or -EACCES. Looks the descriptor up with proc_fd(). */
long  sock_lookup(struct proc *p, int fd, const struct sock_family **fam, void **obj);
/* Is this descriptor an internet socket? (what C3_sbx_confine leaves open) */
bool  sock_fd_is_inet(const struct pfd *f);
/* The object of f if it is a socket of this family, else NULL */
void *sock_object(const struct pfd *f, const struct sock_family *fam);
