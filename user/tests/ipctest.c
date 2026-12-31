/* TEST PROGRAM (user/tests): local inter-process communication through the Linux system calls, with no library in
 * between, the way a ported C library makes them. Driven by tools/proc-test.py. Its children are itself.
 *   ipctest             all checks
 *   ipctest bench       time of a write and a read on a pipe and on an eventfd (nobody waits: the cost of telling)
 * Children: "ipctest echo" sends every byte of fd 0 back on fd 1 (one socket) and ends at the end of the data,
 * "ipctest noperm" runs without permissions, with a socket on fd 0 and fd 1, "ipctest receive" takes descriptors
 * from the socket on fd 0 and uses them. */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"

enum { NR_close = 57, NR_read = 63, NR_write = 64, NR_ioctl = 29, NR_socketpair = 199, NR_sendto = 206,
       NR_recvfrom = 207, NR_setsockopt = 208, NR_getsockopt = 209, NR_shutdown = 210,
       NR_sendmsg = 211, NR_recvmsg = 212, NR_eventfd2 = 19,
       NR_epoll_create1 = 20, NR_epoll_ctl = 21, NR_epoll_pwait = 22, NR_dup3 = 24,
       NR_fcntl = 25,
       NR_fallocate = 47, NR_pread64 = 67, NR_pwrite64 = 68,
       NR_ftruncate = 46, NR_lseek = 62, NR_fstat = 80, NR_memfd_create = 279, NR_socket = 198,
       NR_mmap = 222, NR_munmap = 215, NR_mprotect = 226 };
enum { AF_UNIX = 1, SOCK_STREAM = 1, SOCK_SEQPACKET = 5, SOCK_NONBLOCK = 04000 };
enum { MSG_PEEK = 2, MSG_DONTWAIT = 0x40, MSG_NOSIGNAL = 0x4000, FIONREAD = 0x541B, SOL_SOCKET = 1, SO_TYPE = 3 };
enum { EPERM_ = 1, EFBIG_ = 27, ENOSPC_ = 28, EAGAIN_ = 11, EPIPE_ = 32, EMFILE_ = 24, EAFNOSUPPORT_ = 97, RDHUP = 0x2000 };

#define SC(nr, a, b, c, d) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define TOTAL (1u << 20)

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static int pair(int type, int fd[2]) { return (int)SC(NR_socketpair, AF_UNIX, type, 0, fd); }
static long rd(int fd, void *b, size_t n) { return SC(NR_read, fd, b, n, 0); }
static long wr(int fd, const void *b, size_t n) { return SC(NR_write, fd, b, n, 0); }
static long rcv(int fd, void *b, size_t n, int flags) { return SC(NR_recvfrom, fd, b, n, flags); }
static long snd(int fd, const void *b, size_t n, int flags) { return SC(NR_sendto, fd, b, n, flags); }
static void cl(int fd) { SC(NR_close, fd, 0, 0, 0); }
static long pwr(int fd, const void *b, size_t n, long off) { return SC(NR_pwrite64, fd, b, n, off); }
static long prd(int fd, void *b, size_t n, long off) { return SC(NR_pread64, fd, b, n, off); }
static long alloc_at(int fd, long off, long len) { return SC(NR_fallocate, fd, 0, off, len); }

static int ready(int fd, int events, int timeout_ms)
{
    struct c3_pollfd p = { fd, (int16_t)events, 0 };
    int n = c3_poll(&p, 1, timeout_ms);
    return n < 0 ? n : n ? p.revents : 0;
}

/* Start "ipctest <mode>" with the socket on fd 0 and 1 */
static int child(const char *mode, int sock, uint32_t flags)
{
    const char *argv[] = { "ipctest", mode, NULL };
    struct c3_spawn_fd fds[2] = { { sock, 0 }, { sock, 1 } };
    struct c3_spawn req = { .program = "ipctest", .argv = argv, .fds = fds, .fd_count = 2, .flags = flags };
    return c3_spawn(&req);
}

static int ended(int pid)
{
    int status = -1;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

static void stream(void)
{
    static char block[8192];
    char buf[64];
    int s[2], v = 0;
    CHECK("socketpair", pair(SOCK_STREAM, s) == 0);
    CHECK("empty: writable, not readable", ready(s[0], C3_POLLIN | C3_POLLOUT, 0) == C3_POLLOUT);
    CHECK("write and send", wr(s[0], "hello ", 6) == 6 && snd(s[0], "world", 5, MSG_NOSIGNAL) == 5);
    CHECK("FIONREAD", SC(NR_ioctl, s[1], FIONREAD, &v, 0) == 0 && v == 11);
    CHECK("SO_TYPE", SC(NR_getsockopt, s[1], SOL_SOCKET, SO_TYPE, &v) <= 0);
    CHECK("MSG_PEEK", rcv(s[1], buf, 5, MSG_PEEK) == 5 && !memcmp(buf, "hello", 5));
    CHECK("read merges what was sent", rd(s[1], buf, sizeof(buf)) == 11 && !memcmp(buf, "hello world", 11));
    CHECK("the other direction", wr(s[1], "back", 4) == 4 && rcv(s[0], buf, sizeof(buf), 0) == 4);
    CHECK("MSG_DONTWAIT on an empty socket", rcv(s[0], buf, sizeof(buf), MSG_DONTWAIT) == -EAGAIN_);
    int64_t tv[2] = { 0, 100000 }, got[2] = { 0, 0 };
    uint32_t start = millis();
    CHECK("SO_RCVTIMEO", c3_syscall(NR_setsockopt, s[0], SOL_SOCKET, 20, (long)tv, 16, 0) == 0 &&
                         c3_syscall(NR_getsockopt, s[0], SOL_SOCKET, 20, (long)got, (long)&(int){ 16 }, 0) == 0 && got[1] == 100000 &&
                         rd(s[0], buf, sizeof(buf)) == -EAGAIN_ && millis() - start >= 80);    /* clocks of 10 ms steps */
    long n, sent = 0;
    while ((n = snd(s[0], block, sizeof(block), MSG_DONTWAIT)) > 0) sent += n;
    CHECK("a full socket takes 64 KB and is not writable", sent == 65536 && n == -EAGAIN_ && ready(s[0], C3_POLLOUT, 0) == 0);
    while (rcv(s[1], block, sizeof(block), MSG_DONTWAIT) > 0) { }
    CHECK("and is again after reading", ready(s[0], C3_POLLOUT, 0) == C3_POLLOUT);
    SC(NR_shutdown, s[0], 1, 0, 0);
    CHECK("shutdown: the other end sees the end", ready(s[1], C3_POLLIN | RDHUP, 0) == (C3_POLLIN | RDHUP) &&
          rd(s[1], buf, sizeof(buf)) == 0 && wr(s[0], "x", 1) == -EPIPE_);
    cl(s[0]);
    CHECK("a closed peer: hung up, EPIPE", (ready(s[1], C3_POLLIN, 0) & C3_POLLHUP) && wr(s[1], "x", 1) == -EPIPE_);
    cl(s[1]);
}

static void packets(void)
{
    static char big[20000];
    static char got[sizeof(big)];
    int s[2];
    CHECK("a seqpacket pair", pair(SOCK_SEQPACKET | SOCK_NONBLOCK, s) == 0);
    for (unsigned i = 0; i < sizeof(big); i++) big[i] = (char)(i * 7);
    CHECK("SOCK_NONBLOCK", rcv(s[1], got, sizeof(got), 0) == -EAGAIN_);
    CHECK("two messages", snd(s[0], big, sizeof(big), 0) == sizeof(big) && snd(s[0], "end", 3, 0) == 3);
    CHECK("each comes whole and alone", rcv(s[1], got, sizeof(got), 0) == sizeof(big) && !memcmp(got, big, sizeof(big)) &&
          rcv(s[1], got, sizeof(got), 0) == 3);
    cl(s[0]);
    cl(s[1]);
}

/* A megabyte to a child and back, both sockets non-blocking on this side, waiting with ppoll */
static void echo(void)
{
    static char out[4096], in[4096];
    int s[2];
    pair(SOCK_STREAM, s);
    int pid = child("echo", s[1], 0);
    cl(s[1]);
    unsigned sent = 0, got = 0;
    int wrong = 0;
    while (pid > 0 && got < TOTAL) {
        int r = ready(s[0], C3_POLLIN | (sent < TOTAL ? C3_POLLOUT : 0), 10000);
        if (r <= 0) break;
        if (r & C3_POLLOUT) {
            for (unsigned i = 0; i < sizeof(out); i++) out[i] = (char)((sent + i) % 251);
            long n = snd(s[0], out, TOTAL - sent < sizeof(out) ? TOTAL - sent : sizeof(out), MSG_DONTWAIT);
            if (n > 0) sent += (unsigned)n;
        }
        if (r & C3_POLLIN) {
            long n = rcv(s[0], in, sizeof(in), MSG_DONTWAIT);
            for (long i = 0; i < n; i++) wrong += in[i] != (char)((got + (unsigned)i) % 251);
            if (n > 0) got += (unsigned)n;
            else if (!n) break;
        }
    }
    CHECK("1 MB to another process and back", pid > 0 && got == TOTAL && !wrong);
    SC(NR_shutdown, s[0], 1, 0, 0);
    CHECK("the child sees the end and leaves", ended(pid) == 0);
    CHECK("then this end sees it too", rd(s[0], in, sizeof(in)) == 0);
    cl(s[0]);
}

/* Sockets with a name in the file system (proc/unix.c): a stream through listen/accept, datagrams by name */
struct sun { uint16_t family; char path[108]; };
enum { NR_bind = 200, NR_listen = 201, NR_accept = 202, NR_connect = 203, NR_getsockname = 204, NR_getpeername = 205,
       NR_unlinkat = 35, NR_newfstatat = 79, SOCK_DGRAM = 2, EADDRINUSE_ = 98, ECONNREFUSED_ = 111, ENOTCONN_ = 107 };

static long named(int nr, int fd, const char *path)
{
    struct sun a = { AF_UNIX, { 0 } };
    strcpy(a.path, path);
    return SC(nr, fd, &a, 2 + strlen(path) + 1, 0);
}

static void names(void)
{
    static const char *P = "/tmp/ipctest.sock", *Q = "/tmp/ipctest.dgram";
    char buf[64];
    struct sun who;
    uint32_t len = sizeof(who);
    uint64_t st[32];
    SC(NR_unlinkat, -100, P, 0, 0);
    SC(NR_unlinkat, -100, Q, 0, 0);
    int l = (int)SC(NR_socket, AF_UNIX, SOCK_STREAM, 0, 0), c = (int)SC(NR_socket, AF_UNIX, SOCK_STREAM, 0, 0);
    CHECK("bind and listen on a path", named(NR_bind, l, P) == 0 && SC(NR_listen, l, 4, 0, 0) == 0);
    CHECK("the name is a socket file", c3_syscall(291, -100, (long)P, 0, 0x7ff, (long)st, 0) == 0 &&     /* statx: stx_mode */
                                     (*(uint16_t *)((char *)st + 28) & 0170000) == 0140000);
    int other = (int)SC(NR_socket, AF_UNIX, SOCK_STREAM, 0, 0);
    CHECK("a name in use", named(NR_bind, other, P) == -EADDRINUSE_);
    int plain = vfs_open("/tmp/ipctest.plain", VO_WRITE | VO_CREAT);
    vfs_close(plain);
    CHECK("no such name; an ordinary file", named(NR_connect, other, "/tmp/ipctest.none") == -2 &&
                                            named(NR_connect, other, "/tmp/ipctest.plain") == -ECONNREFUSED_);
    vfs_remove("/tmp/ipctest.plain");
    cl(other);
    CHECK("not connected yet", wr(c, "x", 1) == -ENOTCONN_);
    CHECK("connect", named(NR_connect, c, P) == 0);
    CHECK("the listener is ready", ready(l, 1, 1000) & 1);
    int a = (int)SC(NR_accept, l, 0, 0, 0);
    CHECK("accept and talk", a >= 0 && wr(c, "named", 5) == 5 && rd(a, buf, sizeof(buf)) == 5 && !memcmp(buf, "named", 5) &&
                             wr(a, "back", 4) == 4 && rd(c, buf, sizeof(buf)) == 4);
    CHECK("the peer's name", SC(NR_getpeername, c, &who, &len, 0) == 0 && !strcmp(who.path, P));
    len = sizeof(who);
    CHECK("the listener's name", SC(NR_getsockname, l, &who, &len, 0) == 0 && !strcmp(who.path, P));
    cl(c);
    CHECK("the end of the data", rd(a, buf, sizeof(buf)) == 0);
    cl(a);
    cl(l);
    CHECK("the name stays until it is removed", SC(NR_newfstatat, -100, P, st, 0) == 0);
    c = (int)SC(NR_socket, AF_UNIX, SOCK_STREAM, 0, 0);
    CHECK("nobody listens there any more", named(NR_connect, c, P) == -ECONNREFUSED_);
    cl(c);
    SC(NR_unlinkat, -100, P, 0, 0);

    int d[2];
    CHECK("a datagram pair keeps the borders", pair(SOCK_DGRAM, d) == 0 && wr(d[0], "one", 3) == 3 && wr(d[0], "three", 5) == 5 &&
                                               rd(d[1], buf, 2) == 2 && rd(d[1], buf, sizeof(buf)) == 5);
    cl(d[0]);
    cl(d[1]);
    int r = (int)SC(NR_socket, AF_UNIX, SOCK_DGRAM, 0, 0), s = (int)SC(NR_socket, AF_UNIX, SOCK_DGRAM, 0, 0);
    struct sun to = { AF_UNIX, { 0 } };
    strcpy(to.path, Q);
    CHECK("bind a datagram socket", named(NR_bind, r, Q) == 0 && named(NR_bind, s, P) == 0);
    CHECK("sendto a name", c3_syscall(NR_sendto, s, (long)"hello", 5, 0, (long)&to, sizeof(to)) == 5);
    len = sizeof(who);
    CHECK("recvfrom tells who sent it", c3_syscall(NR_recvfrom, r, (long)buf, sizeof(buf), 0, (long)&who, (long)&len) == 5 &&
                                        !strcmp(who.path, P));
    struct { const void *base; size_t len; } v = { "msg", 3 }, in = { buf, sizeof(buf) };
    struct { void *name; uint32_t namelen; void *iov; size_t iovlen; void *control; size_t controllen; int flags; }
        out = { &to, sizeof(to), &v, 1, NULL, 0, 0 }, got = { &who, sizeof(who), &in, 1, NULL, 0, 0 };
    memset(&who, 0, sizeof(who));
    CHECK("sendmsg to a name, recvmsg tells who", SC(NR_sendmsg, s, &out, 0, 0) == 3 && SC(NR_recvmsg, r, &got, 0, 0) == 3 &&
                                                  got.namelen > 2 && !strcmp(who.path, P));
    CHECK("connect a datagram socket, then send", named(NR_connect, s, Q) == 0 && wr(s, "again", 5) == 5 &&
                                                  rd(r, buf, sizeof(buf)) == 5 && !memcmp(buf, "again", 5));
    cl(r);
    CHECK("nobody there: refused", wr(s, "lost", 4) == -ECONNREFUSED_);
    cl(s);
    SC(NR_unlinkat, -100, P, 0, 0);
    SC(NR_unlinkat, -100, Q, 0, 0);
}

static void limits(void)
{
    int fd[40][2], n = 0, r = 0, odd[2];
    uint64_t few[2] = { 24, 1024 }, usual[2] = { 256, 1024 };
    SC(261, 0, 7, few, 0);                                  /* prlimit64(RLIMIT_NOFILE) */
    while (n < 40 && (r = pair(SOCK_STREAM, fd[n])) == 0) n++;
    CHECK("the descriptor table fills up cleanly", n == 10 && r == -EMFILE_);
    SC(261, 0, 7, usual, 0);
    while (n--) { cl(fd[n][0]); cl(fd[n][1]); }
    int again = 0;
    for (int i = 0; i < 500; i++)
        if (pair(SOCK_STREAM, odd) == 0) { wr(odd[0], "left behind", 11); cl(odd[0]); cl(odd[1]); again++; }
    CHECK("500 pairs in a row: nothing is used up", again == 500);
    CHECK("no other family", SC(NR_socketpair, 2, SOCK_STREAM, 0, odd) == -95 && SC(NR_socketpair, 99, 1, 0, odd) == -EAFNOSUPPORT_);
}

struct msghdr { void *name; uint32_t namelen; struct iovec *iov; size_t iovlen; void *control; size_t controllen; int flags; };
struct iovec { void *base; size_t len; };
struct rights { size_t len; int level, type; int fd[8]; };
enum { SCM_RIGHTS = 1, MSG_CTRUNC = 8, EBADF_ = 9, EINVAL_ = 22 };

/* One message of `text`, with n descriptors */
static long send_fds(int sock, const char *text, const int *fd, unsigned n)
{
    struct iovec v = { (void *)text, strlen(text) };
    struct rights r = { 16 + 4 * n, SOL_SOCKET, SCM_RIGHTS, { 0 } };
    for (unsigned i = 0; i < n; i++) r.fd[i] = fd[i];
    struct msghdr h = { .iov = &v, .iovlen = 1, .control = n ? &r : NULL, .controllen = n ? 16 + 4 * n : 0 };
    return SC(NR_sendmsg, sock, &h, 0, 0);
}

/* Receive into text (64 bytes) with room for `room` descriptors: the bytes; *n descriptors in fd */
static int recv_flags;              /* flags of the next recvmsg */
static long recv_fds(int sock, char *text, int *fd, unsigned room, unsigned *n, int *flags)
{
    struct iovec v[2] = { { text, 3 }, { text + 3, 60 } };          /* scattered */
    struct rights r = { 0, 0, 0, { 0 } };
    struct msghdr h = { .iov = v, .iovlen = 2, .control = &r, .controllen = room ? 16 + 4 * room : 0 };
    memset(text, 0, 64);
    long got = SC(NR_recvmsg, sock, &h, recv_flags, 0);
    *n = got >= 0 && h.controllen ? (unsigned)(r.len - 16) / 4 : 0;
    for (unsigned i = 0; i < *n; i++) fd[i] = r.fd[i];
    *flags = got >= 0 ? h.flags : 0;
    return got;
}

/* The child's half of passing(): a file, the writing end of a pipe and a socket arrive; use each */
static int receive(void)
{
    char text[64], buf[16];
    int fd[8], flags;
    unsigned n;
    if (recv_fds(0, text, fd, 8, &n, &flags) != 5 || strcmp(text, "three") || n != 3 || flags) return 1;
    if (rd(fd[0], buf, sizeof(buf)) != 7 || memcmp(buf, "in file", 7)) return 2;
    if (wr(fd[1], "piped", 5) != 5) return 3;
    if (wr(fd[2], "socketed", 8) != 8) return 4;
    return 0;
}

static void passing(void)
{
    char text[64], buf[16];
    int s[2], t[2], p[2], fd[8], got[8], flags;
    unsigned n;
    pair(SOCK_STREAM, s);
    pair(SOCK_STREAM, t);
    pipe2(p, 0);
    int file = vfs_open("/tmp/ipctest", VO_READ | VO_WRITE | VO_CREAT | VO_TRUNC);
    vfs_write(file, "in file", 7);
    vfs_seek(file, 0, 0);

    int pid = child("receive", s[1], 0);
    fd[0] = file;
    fd[1] = p[1];
    fd[2] = t[1];
    CHECK("sendmsg with three descriptors", send_fds(s[0], "three", fd, 3) == 5);
    cl(file);
    cl(p[1]);
    cl(t[1]);
    CHECK("another process reads the file, writes the pipe and the socket", ended(pid) == 0);
    CHECK("and what it wrote arrives", rd(p[0], buf, sizeof(buf)) == 5 && !memcmp(buf, "piped", 5) &&
          rd(t[0], buf, sizeof(buf)) == 8 && !memcmp(buf, "socketed", 8));
    CHECK("then both ends are gone", rd(p[0], buf, sizeof(buf)) == 0 && rd(t[0], buf, sizeof(buf)) == 0);
    cl(p[0]);
    cl(t[0]);

    int event = (int)SC(NR_eventfd2, 0, 0, 0, 0);
    fd[0] = fd[1] = event;
    CHECK("the same descriptor twice", send_fds(s[0], "twice", fd, 2) == 5 && recv_fds(s[1], text, got, 8, &n, &flags) == 5 &&
          n == 2 && got[0] != got[1] && got[0] != event);
    uint64_t one = 1;
    CHECK("is one object under three numbers", wr(got[0], &one, 8) == 8 && rd(event, &one, 8) == 8 && one == 1);
    cl(got[0]);
    CHECK("which lasts while one is open", wr(got[1], &one, 8) == 8 && rd(event, &one, 8) == 8);
    cl(got[1]);

    fd[0] = fd[1] = fd[2] = event;
    CHECK("too little room: what fits, MSG_CTRUNC", send_fds(s[0], "short", fd, 3) == 5 &&
          recv_fds(s[1], text, got, 1, &n, &flags) == 5 && flags == MSG_CTRUNC && n >= 1);
    for (unsigned i = 0; i < n; i++) cl(got[i]);
    fd[0] = 0;
    CHECK("the terminal cannot be sent", send_fds(s[0], "tty", fd, 1) == -EINVAL_);
    fd[0] = 31;
    CHECK("a closed descriptor cannot be sent", send_fds(s[0], "bad", fd, 1) == -EBADF_);
    int net = (int)SC(NR_socket, 2, 2, 0, 0);                  /* AF_INET, SOCK_DGRAM */
    fd[0] = net;
    CHECK("a network socket cannot be sent", net >= 0 && send_fds(s[0], "net", fd, 1) == -EINVAL_);
    cl(net);
    cl(event);

    /* far more than the 64 open files of the system, never received: nothing may be kept */
    int ok = 0;
    for (int i = 0; i < 200; i++) {
        file = vfs_open("/tmp/ipctest", VO_READ);
        fd[0] = file;
        ok += file >= 0 && send_fds(s[0], "drop", fd, 1) == 4 && (cl(file), rd(s[1], buf, sizeof(buf)) == 4);
    }
    CHECK("descriptors that read() passes over are closed", ok == 200);
    /* more than the 1024 sockets of a 128 MB machine: each pair holds itself and must be collected */
    ok = 0;
    for (int i = 0; i < 600; i++) {
        if (pair(SOCK_STREAM, t)) break;
        file = vfs_open("/tmp/ipctest", VO_READ);
        fd[0] = t[1];
        fd[1] = file;
        ok += send_fds(t[0], "self", fd, 2) == 4;
        cl(t[0]);
        cl(t[1]);
        cl(file);
    }
    CHECK("sockets sent over themselves and closed are collected", ok == 600);
    file = vfs_open("/tmp/ipctest", VO_READ);
    CHECK("and the files that went with them are closed", file >= 0);
    cl(file);
    vfs_remove("/tmp/ipctest");
    cl(s[0]);
    cl(s[1]);
}

#define epoll_event linux_epoll_event   /* abi.h: its layout is the architecture's */
enum { EPOLL_CTL_ADD = 1, EPOLL_CTL_DEL = 2, EPOLL_CTL_MOD = 3, EEXIST_ = 17, ENOENT_ = 2 };
#define EPOLLIN      0x001u
#define EPOLLOUT     0x004u
#define EPOLLHUP     0x010u
#define EPOLLRDHUP   0x2000u
#define EPOLLONESHOT (1u << 30)
#define EPOLLET      (1u << 31)

static long ctl(int ep, int op, int fd, uint32_t events, uint64_t data)
{
    struct epoll_event e = { .events = events, .data = data };
    return SC(NR_epoll_ctl, ep, op, fd, &e);
}

/* One wait: the number of events; the first one in *e */
static long await(int ep, struct epoll_event *e, int timeout_ms)
{
    struct epoll_event got[8];
    long n = SC(NR_epoll_pwait, ep, got, 8, timeout_ms);
    *e = n > 0 ? got[0] : (struct epoll_event){ 0 };
    return n;
}

static void epolls(void)
{
    struct epoll_event e;
    char buf[64];
    int s[2], t[2];
    int ep = (int)SC(NR_epoll_create1, 0, 0, 0, 0);
    pair(SOCK_STREAM, s);
    CHECK("epoll_create1 and add", ep >= 0 && ctl(ep, EPOLL_CTL_ADD, s[0], EPOLLIN, 7) == 0);
    CHECK("added twice, or never", ctl(ep, EPOLL_CTL_ADD, s[0], EPOLLIN, 7) == -EEXIST_ && ctl(ep, EPOLL_CTL_DEL, s[1], 0, 0) == -ENOENT_);
    CHECK("nothing yet, at once and after a while", await(ep, &e, 0) == 0 && await(ep, &e, 20) == 0);
    wr(s[1], "ab", 2);
    CHECK("level: reported as long as data waits", await(ep, &e, 1000) == 1 && e.events == EPOLLIN && e.data == 7 && await(ep, &e, 0) == 1);
    rd(s[0], buf, sizeof(buf));
    CHECK("and not after it was read", await(ep, &e, 0) == 0);

    CHECK("change to edge-triggered", ctl(ep, EPOLL_CTL_MOD, s[0], EPOLLIN | EPOLLRDHUP | EPOLLET, 8) == 0);
    wr(s[1], "cd", 2);
    CHECK("edge: reported once", await(ep, &e, 1000) == 1 && e.data == 8 && await(ep, &e, 0) == 0);
    wr(s[1], "ef", 2);
    CHECK("and again when more arrives, read or not", await(ep, &e, 1000) == 1 && await(ep, &e, 0) == 0);
    rd(s[0], buf, sizeof(buf));
    wr(s[1], "g", 1);
    CHECK("also when it arrives between two waits", await(ep, &e, 0) == 1);
    rd(s[0], buf, sizeof(buf));

    ctl(ep, EPOLL_CTL_MOD, s[0], EPOLLOUT | EPOLLET, 9);
    CHECK("an edge for room that is there", await(ep, &e, 0) == 1 && e.events == EPOLLOUT && await(ep, &e, 0) == 0);
    ctl(ep, EPOLL_CTL_MOD, s[0], EPOLLIN | EPOLLONESHOT, 10);
    wr(s[1], "h", 1);
    CHECK("one-shot: once, until it is armed again", await(ep, &e, 0) == 1 && await(ep, &e, 0) == 0 &&
          ctl(ep, EPOLL_CTL_MOD, s[0], EPOLLIN | EPOLLONESHOT, 11) == 0 && await(ep, &e, 0) == 1 && e.data == 11);
    rd(s[0], buf, sizeof(buf));

    ctl(ep, EPOLL_CTL_MOD, s[0], EPOLLIN | EPOLLRDHUP | EPOLLET, 12);
    await(ep, &e, 0);
    cl(s[1]);
    CHECK("the other end closes", await(ep, &e, 1000) == 1 && e.events == (EPOLLIN | EPOLLRDHUP | EPOLLHUP));
    cl(s[0]);
    CHECK("a closed descriptor leaves the list", await(ep, &e, 0) == 0);

    /* the number is used again, very likely with the same memory behind it */
    int added = 0;
    for (int i = 0; i < 100; i++) {
        pair(SOCK_STREAM, t);
        added += ctl(ep, EPOLL_CTL_ADD, t[0], EPOLLIN, i) == 0;
        wr(t[1], "x", 1);
        added += await(ep, &e, 0) == 1 && e.data == (uint64_t)i;
        cl(t[0]);
        cl(t[1]);
    }
    CHECK("and can be added again for what has its number next", added == 200);

    /* a child's echo wakes a wait that has no limit */
    pair(SOCK_STREAM, s);
    int pid = child("echo", s[1], 0);
    cl(s[1]);
    ctl(ep, EPOLL_CTL_ADD, s[0], EPOLLIN | EPOLLET, 13);
    int rounds = 0;
    for (int i = 0; pid > 0 && i < 2000; i++) {
        if (wr(s[0], "p", 1) != 1 || await(ep, &e, 5000) != 1 || rcv(s[0], buf, sizeof(buf), MSG_DONTWAIT) != 1) break;
        rounds++;
    }
    CHECK("2000 round trips with a child, each woken by an edge", rounds == 2000);
    SC(NR_shutdown, s[0], 1, 0, 0);
    ended(pid);
    cl(s[0]);
    CHECK("closing the instance", SC(NR_close, ep, 0, 0, 0) == 0 && await(ep, &e, 0) == -EBADF_);
}

enum { F_DUPFD_ = 0, F_GETFD = 1, F_SETFD = 2, F_GETFL = 3, F_SETFL = 4, O_NONBLOCK_ = 04000, O_CLOEXEC_ = 02000000,
       MSG_CMSG_CLOEXEC = 0x40000000 };

static long fc(int fd, int cmd, int arg) { return SC(NR_fcntl, fd, cmd, arg, 0); }

static void flags_of_descriptors(void)
{
    char text[64], buf[8];
    int s[2], t[2], got[8], flags, event = (int)SC(NR_eventfd2, 0, O_CLOEXEC_, 0, 0);
    unsigned n;
    pair(SOCK_STREAM | SOCK_NONBLOCK | O_CLOEXEC_, s);
    CHECK("SOCK_NONBLOCK and SOCK_CLOEXEC show in fcntl", (fc(s[0], F_GETFL, 0) & O_NONBLOCK_) && fc(s[0], F_GETFD, 0) == 1 &&
          fc(event, F_GETFD, 0) == 1 && rd(s[0], buf, 1) == -EAGAIN_);
    pair(SOCK_STREAM, t);
    CHECK("without them neither", !(fc(t[0], F_GETFL, 0) & O_NONBLOCK_) && fc(t[0], F_GETFD, 0) == 0);
    CHECK("F_SETFL O_NONBLOCK works", fc(t[0], F_SETFL, O_NONBLOCK_) == 0 && rd(t[0], buf, 1) == -EAGAIN_);
    CHECK("F_SETFD sets and clears", fc(t[0], F_SETFD, 1) == 0 && fc(t[0], F_GETFD, 0) == 1 && fc(t[0], F_SETFD, 0) == 0 &&
          fc(t[0], F_GETFD, 0) == 0);
    int copy = (int)fc(s[0], F_DUPFD_, 0);
    CHECK("a duplicate starts without FD_CLOEXEC", copy >= 0 && fc(copy, F_GETFD, 0) == 0 && fc(s[0], F_GETFD, 0) == 1);
    cl(copy);

    send_fds(t[1], "keep", &event, 1);
    recv_fds(t[0], text, got, 1, &n, &flags);
    CHECK("a received descriptor has no FD_CLOEXEC", n == 1 && fc(got[0], F_GETFD, 0) == 0);
    cl(got[0]);
    recv_flags = MSG_CMSG_CLOEXEC;
    send_fds(t[1], "exec", &event, 1);
    recv_fds(t[0], text, got, 1, &n, &flags);
    recv_flags = 0;
    CHECK("unless MSG_CMSG_CLOEXEC asks for it", n == 1 && fc(got[0], F_GETFD, 0) == 1);
    cl(got[0]);
    cl(event);
    cl(s[0]); cl(s[1]); cl(t[0]); cl(t[1]);
}

/* Two programs started one after the other, each with one end: the first hands the second a pipe */
static void between_children(void)
{
    int s[2];
    pair(SOCK_STREAM, s);
    int taker = child("receive-one", s[1], 0);
    int giver = child("give-one", s[0], 0);
    cl(s[0]);
    cl(s[1]);
    CHECK("one helper passes a descriptor to another", taker > 0 && giver > 0 && ended(giver) == 0 && ended(taker) == 0);
}

enum { MFD_CLOEXEC_ = 1, MFD_ALLOW_SEALING = 2, F_ADD_SEALS = 1033, F_GET_SEALS = 1034, EPERM_F = 1,
       SEAL_SEAL = 1, SEAL_SHRINK = 2, SEAL_GROW = 4, SEAL_WRITE = 8, SEAL_FUTURE_WRITE = 16 };

static long size_of(int fd)
{
    uint64_t st[18] = { 0 };                        /* Linux's struct stat (144 bytes at most): the size is the seventh word */
    return SC(NR_fstat, fd, st, 0, 0) ? -1 : (long)st[6];
}

/* The file half of memfd: no mapping yet */
static void memory_files(void)
{
    static char big[10000], back[10000];
    char buf[16], text[64];
    int s[2], got[8], flags;
    unsigned n;
    int m = (int)SC(NR_memfd_create, "test", MFD_CLOEXEC_ | MFD_ALLOW_SEALING, 0, 0);
    CHECK("memfd_create", m >= 0 && fc(m, F_GETFD, 0) == 1 && size_of(m) == 0 && fc(m, F_GET_SEALS, 0) == 0);
    for (unsigned i = 0; i < sizeof(big); i++) big[i] = (char)(i % 253);
    CHECK("write across pages grows it", wr(m, big, sizeof(big)) == sizeof(big) && size_of(m) == sizeof(big));
    CHECK("and reads back", SC(NR_lseek, m, 0, 0, 0) == 0 && rd(m, back, sizeof(back)) == sizeof(back) &&
          !memcmp(big, back, sizeof(big)) && rd(m, back, 1) == 0);
    CHECK("ftruncate shorter then longer: zeros", SC(NR_ftruncate, m, 10, 0, 0) == 0 && SC(NR_ftruncate, m, 5000, 0, 0) == 0 &&
          SC(NR_lseek, m, 8, 0, 0) == 8 && rd(m, buf, 4) == 4 && buf[0] == 8 && buf[1] == 9 && !buf[2] && !buf[3]);
    CHECK("a large size costs nothing", SC(NR_ftruncate, m, 200 << 20, 0, 0) == 0 && size_of(m) == 200 << 20);
    SC(NR_ftruncate, m, 8, 0, 0);
    pair(SOCK_STREAM, s);
    send_fds(s[0], "mem", &m, 1);
    recv_fds(s[1], text, got, 1, &n, &flags);
    CHECK("sent over a socket it is the same file", n == 1 && size_of(got[0]) == 8);
    CHECK("sealed against shrinking and growing", fc(got[0], F_ADD_SEALS, SEAL_SHRINK | SEAL_GROW) == 0 &&
          SC(NR_ftruncate, m, 4, 0, 0) == -EPERM_F && SC(NR_ftruncate, m, 16, 0, 0) == -EPERM_F &&
          fc(m, F_GET_SEALS, 0) == (SEAL_SHRINK | SEAL_GROW));
    SC(NR_lseek, m, 0, 0, 0);
    CHECK("then against writing, then against more seals", fc(m, F_ADD_SEALS, SEAL_WRITE | SEAL_SEAL) == 0 &&
          wr(m, "x", 1) == -EPERM_F && fc(m, F_ADD_SEALS, SEAL_GROW) == -EPERM_F);
    cl(got[0]);
    cl(m);
    int plain = (int)SC(NR_memfd_create, "plain", 0, 0, 0);
    CHECK("without MFD_ALLOW_SEALING no seal can be added", fc(plain, F_ADD_SEALS, SEAL_GROW) == -EPERM_F && fc(plain, F_GETFD, 0) == 0);
    cl(plain);
    int ok = 0;
    for (int i = 0; i < 300; i++) {
        int f = (int)SC(NR_memfd_create, "many", 0, 0, 0);
        ok += f >= 0 && SC(NR_ftruncate, f, 1 << 20, 0, 0) == 0 && SC(NR_lseek, f, -100, 2, 0) > 0 && wr(f, big, 100) == 100;
        cl(f);
    }
    CHECK("300 in a row: their pages come back", ok == 300);
    cl(s[0]);
    cl(s[1]);
}

enum { EBUSY_ = 16, ENOSYS_ = 38, PROT_READ_ = 1, PROT_WRITE_ = 2, PROT_EXEC_ = 4, MAP_SHARED_ = 1, MAP_PRIVATE_ = 2, EACCES_ = 13 };
#define SHARED_BYTES (64 * 1024)

static long map(int fd, size_t len, int prot, int flags, long off)
{
    return c3_syscall(NR_mmap, 0, (long)len, prot, flags, fd, off);
}
static long unmap(long at, size_t len) { return SC(NR_munmap, at, len, 0, 0); }

/* The child of mapping(): takes a memfd from the socket, maps it and answers each byte with one of its own */
static int mapper(void)
{
    char text[64], c;
    int got[8], flags;
    unsigned n;
    if (recv_fds(0, text, got, 8, &n, &flags) != 3 || n != 1) return 1;
    long at = map(got[0], SHARED_BYTES, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    if (at < 0) return 2;
    cl(got[0]);                                                     /* the mapping holds it */
    volatile char *m = (volatile char *)at;
    if (m[0] != 'p' || m[SHARED_BYTES - 1] != 'w') return 3;        /* mapped by the parent, and written */
    m[1] = 'c';
    m[20000] = 'd';
    if (wr(0, "a", 1) != 1 || rd(0, &c, 1) != 1) return 4;
    return m[2] != 'e';
}

static void mapping(void)
{
    char c;
    int s[2];
    int fd = (int)SC(NR_memfd_create, "shared", MFD_ALLOW_SEALING, 0, 0);
    SC(NR_ftruncate, fd, SHARED_BYTES, 0, 0);
    long at = map(fd, SHARED_BYTES, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    CHECK("mmap of a memfd", at > 0);
    CHECK("no write seal while it is mapped", fc(fd, F_ADD_SEALS, SEAL_WRITE) == -EBUSY_);
    CHECK("nor executable afterwards", SC(NR_mprotect, at, 4096, PROT_READ_ | PROT_EXEC_, 0) == -EACCES_);
    volatile char *m = (volatile char *)at;
    wr(fd, "p", 1);
    CHECK("what was written is seen in the mapping", m[0] == 'p' && m[100] == 0);
    m[SHARED_BYTES - 1] = 'w';
    SC(NR_lseek, fd, SHARED_BYTES - 1, 0, 0);
    CHECK("and what is stored there is read", rd(fd, &c, 1) == 1 && c == 'w');

    pair(SOCK_STREAM, s);
    int pid = child("mapper", s[1], 0);
    cl(s[1]);
    send_fds(s[0], "map", &fd, 1);
    CHECK("another process maps what it was sent", rd(s[0], &c, 1) == 1 && c == 'a');
    CHECK("both see the same memory", m[1] == 'c' && m[20000] == 'd');
    m[2] = 'e';
    wr(s[0], "b", 1);
    CHECK("in both directions", ended(pid) == 0);
    cl(s[0]);

    long second = map(fd, 4096, PROT_READ_, MAP_SHARED_, 16384);
    CHECK("a second mapping, at an offset, read only", second > 0 && ((volatile char *)second)[20000 - 16384] == 'd');
    cl(fd);
    CHECK("the memory lasts as long as a mapping", m[1] == 'c' && ((volatile char *)second)[3616] == 'd');
    CHECK("unmapped, in any order", unmap(at, 4096) == 0 && m[20000] == 'd' && unmap(at + 4096, SHARED_BYTES - 4096) == 0 &&
          unmap(second, 4096) == 0);

    fd = (int)SC(NR_memfd_create, "no", MFD_ALLOW_SEALING, 0, 0);
    SC(NR_ftruncate, fd, 4096, 0, 0);
    CHECK("not executable, not private, not at an odd offset", map(fd, 4096, PROT_READ_ | PROT_EXEC_, MAP_SHARED_, 0) == -EACCES_ &&
          map(fd, 4096, PROT_READ_, MAP_PRIVATE_, 0) == -EINVAL_ && map(fd, 4096, PROT_READ_, MAP_SHARED_, 1) == -EINVAL_);
    long ro = map(fd, 4096, PROT_READ_, MAP_SHARED_, 0);
    CHECK("a read-only mapping holds off the seal too", ro > 0 && fc(fd, F_ADD_SEALS, SEAL_WRITE) == -EBUSY_);
    unmap(ro, 4096);
    CHECK("once unmapped the seal is taken", fc(fd, F_ADD_SEALS, SEAL_WRITE) == 0);
    ro = map(fd, 4096, PROT_READ_, MAP_SHARED_, 0);
    CHECK("and cannot be made writable by mprotect", SC(NR_mprotect, ro, 4096, PROT_READ_ | PROT_WRITE_, 0) == -EACCES_);
    int later = (int)SC(NR_memfd_create, "later", MFD_ALLOW_SEALING, 0, 0);
    SC(NR_ftruncate, later, 4096, 0, 0);
    fc(later, F_ADD_SEALS, SEAL_FUTURE_WRITE);
    long view = map(later, 4096, PROT_READ_, MAP_SHARED_, 0);
    CHECK("nor after F_SEAL_FUTURE_WRITE", view > 0 && SC(NR_mprotect, view, 4096, PROT_READ_ | PROT_WRITE_, 0) == -EACCES_);
    unmap(view, 4096);
    /* a part of a range keeps what the range was made with */
    SC(NR_ftruncate, later, 3 * 4096, 0, 0);
    view = map(later, 3 * 4096, PROT_READ_, MAP_SHARED_, 0);
    CHECK("nor a part of one", view > 0 && SC(NR_mprotect, view + 4096, 4096, PROT_READ_, 0) == 0 &&
          SC(NR_mprotect, view + 4096, 4096, PROT_READ_ | PROT_WRITE_, 0) == -EACCES_);
    unmap(view, 3 * 4096);
    int before = (int)SC(NR_memfd_create, "before", MFD_ALLOW_SEALING, 0, 0);
    SC(NR_ftruncate, before, 4096, 0, 0);
    view = map(before, 4096, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    CHECK("one made writable before F_SEAL_FUTURE_WRITE stays so", fc(before, F_ADD_SEALS, SEAL_FUTURE_WRITE) == 0 &&
          SC(NR_mprotect, view, 4096, PROT_READ_, 0) == 0 && SC(NR_mprotect, view, 4096, PROT_READ_ | PROT_WRITE_, 0) == 0);
    unmap(view, 4096);
    cl(before);
    cl(later);
    CHECK("write-sealed: read only", ro > 0 && map(fd, 4096, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0) == -EPERM_F);
    unmap(ro, 4096);
    cl(fd);

    /* more than the pool of a 128 MB machine, one after another: every page comes back */
    int ok = 0;
    for (int i = 0; i < 100; i++) {
        fd = (int)SC(NR_memfd_create, "many", 0, 0, 0);
        SC(NR_ftruncate, fd, 2 << 20, 0, 0);
        at = map(fd, 2 << 20, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
        if (at < 0) break;
        for (long o = 0; o < 2 << 20; o += 4096) ((volatile char *)at)[o] = 1;
        cl(fd);
        ok += unmap(at, 2 << 20) == 0;
    }
    CHECK("200 MB mapped and given back", ok == 100);
}

/* A process without permissions, with a memfd of 1 MB on fd 3, a file on fd 4 and the socket on fd 0 */
static int boxed(void)
{
    char c, buf[8];
    if (SC(NR_memfd_create, "no", 0, 0, 0) != -EPERM_) return 1;
    /* a restriction level maps no file, also one of the disk that it was given open */
    if (map(4, 4096, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0) != -EPERM_) return 2;
    if (map(3, 4096, PROT_READ_ | PROT_EXEC_, MAP_SHARED_, 0) != -EPERM_) return 3;
    long at = map(3, 1 << 20, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    if (at < 0) return 4;
    if (SC(NR_mprotect, at, 4096, PROT_READ_ | PROT_EXEC_, 0) != -EPERM_) return 5;
    if (SC(NR_ftruncate, 3, 10, 0, 0) != -EPERM_ || SC(NR_ftruncate, 3, 2 << 20, 0, 0) != -EPERM_) return 6;
    if (SC(NR_lseek, 3, 0, 2, 0) != 1 << 20 || wr(3, "grow", 4) != -EPERM_) return 7;
    if (pwr(3, "grow", 4, 1 << 20) != -EPERM_ || alloc_at(3, 0, 2 << 20) != -EPERM_) return 14;
    if (SC(NR_lseek, 3, 0, 0, 0) || wr(3, "in", 2) != 2) return 8;
    if (fc(3, F_ADD_SEALS, SEAL_GROW) != -EPERM_F || fc(3, F_GET_SEALS, 0) != 0) return 13;
    volatile char *m = (volatile char *)at;
    if (m[0] != 'i' || m[5000] != 0) return 9;                      /* a new page is zeros */
    m[5000] = 'k';
    if (wr(0, "a", 1) != 1 || rd(0, &c, 1) != 1) return 10;
    /* the other side has made the file shorter than a page: what was touched stays, the rest is gone */
    if (m[0] != 'i' || m[5000] != 'k' || SC(NR_lseek, 3, 0, 2, 0) != 100 || rd(3, buf, 1) != 0) return 11;
    wr(0, "b", 1);
    c = m[500000];                                                  /* past the end: ends this process */
    return 12;
}

/* Maps the memfd on fd 3 and touches all of it, with a memory limit set by whoever started it */
static int greedy(void)
{
    long at = map(3, 16 << 20, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    if (at < 0) return 1;
    cl(3);                                                          /* the limit holds without the descriptor */
    for (long o = 0; o < 16 << 20; o += 4096) ((volatile char *)at)[o] = 1;
    return 2;
}

/* A second thread, as threadtest.c starts one: it makes system calls only (the C library is not thread-safe) */
#define THREAD_FLAGS  (0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x100000 | 0x200000)
static char thread_stack[8192] __attribute__((aligned(16)));
static volatile int thread_tid;                         /* the kernel clears it when the thread is gone */

static long clone_on(char *stack, size_t size, volatile int *tid, void (*fn)(void *), void *arg)
{
    return test_clone(THREAD_FLAGS, stack + size, tid, tid, (void *)fn, arg);
}

static long clone_call(void (*fn)(void *), void *arg)
{
    return clone_on(thread_stack, sizeof(thread_stack), &thread_tid, fn, arg);
}

static void nap(long ms)
{
    int64_t ts[2] = { ms / 1000, (ms % 1000) * 1000000 };
    SC(101, ts, 0, 0, 0);
}

static void join(void)
{
    for (int i = 0; i < 1000 && thread_tid; i++) nap(5);
}

struct reader { int fd; void *into; volatile long result; };

static void read_thread(void *arg)
{
    struct reader *r = arg;
    r->result = rd(r->fd, r->into, 4096);
}

/* A read() that waits on a pipe holds the page of a memfd it will write to, also after the mapping is gone */
static void held_page(void)
{
    static char data[4096];
    int p[2];
    pipe2(p, 0);
    int fd = (int)SC(NR_memfd_create, "held", MFD_ALLOW_SEALING, 0, 0);
    SC(NR_ftruncate, fd, 4096, 0, 0);
    long at = map(fd, 4096, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    ((volatile char *)at)[0] = 1;                                   /* the page exists */
    struct reader r = { p[0], (void *)at, 0 };
    CHECK("a second thread", clone_call(read_thread, &r) > 0);
    nap(100);
    unmap(at, 4096);
    CHECK("no write seal while a read() still holds a page", fc(fd, F_ADD_SEALS, SEAL_WRITE) == -EBUSY_);
    memset(data, 7, sizeof(data));
    wr(p[1], data, sizeof(data));
    join();
    long sealed = fc(fd, F_ADD_SEALS, SEAL_WRITE);      /* the read may have taken less: the writer goes page by page */
    if (r.result <= 0 || sealed) printf("     read %d, seal %d\n", (int)r.result, (int)sealed);
    CHECK("and it is taken once the read is over", r.result > 0 && !sealed);
    cl(fd);
    cl(p[0]);
    cl(p[1]);
}

static void sleep_thread(void *arg) { nap(300); }

/* A program that restricts itself to a player: not while it has a writable mapping of a memfd. Started with no
 * descriptors of its own. */
static int player(void)
{
    int fd = (int)SC(NR_memfd_create, "mine", 0, 0, 0);
    SC(NR_ftruncate, fd, 4096, 0, 0);
    long at = map(fd, 4096, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    cl(fd);                                                         /* the mapping stays */
    if (at < 0) return 1;
    if (SC(C3_sbx_restrict, C3_RESTRICT_PLAYER, 0, 0, 0) != -EBUSY_) return 2;
    if (SC(NR_mprotect, at, 4096, PROT_READ_, 0)) return 3;
    if (clone_call(sleep_thread, NULL) <= 0) return 6;
    if (SC(C3_sbx_restrict, C3_RESTRICT_PLAYER, 0, 0, 0) != -EBUSY_) return 7;      /* not with two threads */
    join();
    nap(50);
    if (SC(C3_sbx_restrict, C3_RESTRICT_PLAYER, 0, 0, 0)) return 4;
    if (SC(NR_mprotect, at, 4096, PROT_READ_ | PROT_WRITE_, 0) != -EPERM_) return 5;
    return 0;
}

static int start(const char *mode, int sock, int memfd, int file, uint32_t flags, uint32_t mem_max_kb)
{
    const char *argv[] = { "ipctest", mode, NULL };
    struct c3_spawn_fd fds[3] = { { sock, 0 }, { memfd, 3 }, { file, 4 } };
    struct c3_spawn req = { .program = "ipctest", .argv = argv, .fds = fds, .fd_count = file < 0 ? 2 : 3,
                            .flags = flags, .mem_max_kb = mem_max_kb };
    return c3_spawn(&req);
}

static void boxed_memory(void)
{
    char c;
    int s[2];
    const char *argv[] = { "ipctest", "player", NULL };
    struct c3_spawn_fd none[1];
    struct c3_spawn req = { .program = "ipctest", .argv = argv, .fds = none, .fd_count = 0 };
    int pid = c3_spawn(&req), code = pid > 0 ? ended(pid) : -1;
    if (code) printf("     player ended with %d\n", code);
    CHECK("no player while a memfd is mapped writable or with a second thread; then it stays read-only", !code);
    int fd = (int)SC(NR_memfd_create, "boxed", MFD_ALLOW_SEALING, 0, 0);
    SC(NR_ftruncate, fd, 1 << 20, 0, 0);
    int file = vfs_open("/tmp/ipctest", VO_READ | VO_WRITE | VO_CREAT);
    pair(SOCK_STREAM, s);
    pid = start("boxed", s[1], fd, file, C3_SPAWN_NO_PERMS, 0);
    cl(s[1]);
    CHECK("without permissions: maps the memfd it was given", pid > 0 && rd(s[0], &c, 1) == 1 && c == 'a');
    SC(NR_ftruncate, fd, 100, 0, 0);
    wr(s[0], "b", 1);
    CHECK("survives a shrink, is ended past the end", rd(s[0], &c, 1) == 1 && c == 'b' && ended(pid) == 11);
    cl(s[0]);
    cl(file);
    vfs_remove("/tmp/ipctest");

    SC(NR_ftruncate, fd, 16 << 20, 0, 0);
    pair(SOCK_STREAM, s);
    pid = start("greedy", s[1], fd, -1, C3_SPAWN_NO_PERMS, 0);
    CHECK("16 MB of a memfd mapped and touched without a limit", pid > 0 && ended(pid) == 2 << 8);
    pid = start("greedy", s[1], fd, -1, C3_SPAWN_NO_PERMS, 4096);
    cl(s[1]);
    cl(fd);
    CHECK("with a limit of 4 MB it is ended as out of memory: mapped pages count", pid > 0 && ended(pid) == 9);
    cl(s[0]);
}

/* st_blocks, in units of 512 bytes */
static long blocks_of(int fd)
{
    uint64_t st[18] = { 0 };                        /* Linux's struct stat, as above: st_blocks is the ninth word */
    return SC(NR_fstat, fd, st, 0, 0) ? -1 : (long)st[8];
}

/* fallocate(), pread64(), pwrite64() and st_blocks */
static void positional(void)
{
    static char big[10000], back[10000];
    char buf[8];
    for (unsigned i = 0; i < sizeof(big); i++) big[i] = (char)(i % 249);
    int fd = (int)SC(NR_memfd_create, "at", MFD_ALLOW_SEALING, 0, 0);
    CHECK("fallocate grows it and takes no page", alloc_at(fd, 100, 1l << 30) == 0 && size_of(fd) == (1l << 30) + 100 &&
          blocks_of(fd) == 0);
    CHECK("and never shrinks it", alloc_at(fd, 0, 10) == 0 && size_of(fd) == (1l << 30) + 100);
    CHECK("an end past the largest offset is -EFBIG, a negative one -EINVAL", alloc_at(fd, INT64_MAX, 1) == -EFBIG_ &&
          alloc_at(fd, 1, INT64_MAX) == -EFBIG_ && alloc_at(fd, -1, 10) == -EINVAL_ && alloc_at(fd, 0, 0) == -EINVAL_);
    SC(NR_ftruncate, fd, 0, 0, 0);
    SC(NR_lseek, fd, 5, 0, 0);
    CHECK("pwrite across pages grows it", pwr(fd, big, sizeof(big), 3 * 4096 - 7) == sizeof(big) &&
          size_of(fd) == 3 * 4096 - 7 + (long)sizeof(big));
    CHECK("pread reads it back, holes as zeros", prd(fd, back, sizeof(back), 3 * 4096 - 7) == sizeof(back) &&
          !memcmp(big, back, sizeof(big)) && prd(fd, buf, 4, 0) == 4 && !buf[0] && !buf[3]);
    CHECK("short at the end, nothing past it", prd(fd, back, sizeof(back), size_of(fd) - 3) == 3 &&
          prd(fd, buf, 4, size_of(fd) + 10) == 0);
    CHECK("the position stays", SC(NR_lseek, fd, 0, 1, 0) == 5);
    /* what was written lies in the pages 2 to 5 */
    CHECK("st_blocks counts the pages held, not the size", blocks_of(fd) == 4 * 8);
    CHECK("and follows a cut", SC(NR_ftruncate, fd, 4 * 4096, 0, 0) == 0 && blocks_of(fd) == 2 * 8 &&
          SC(NR_ftruncate, fd, 1 << 20, 0, 0) == 0 && blocks_of(fd) == 2 * 8);
    CHECK("bad offsets are -EINVAL", pwr(fd, "x", 1, -1) == -EINVAL_ && prd(fd, buf, 1, -1) == -EINVAL_ &&
          pwr(fd, "xy", 2, INT64_MAX - 1) == -EINVAL_ && prd(fd, buf, 2, INT64_MAX - 1) == -EINVAL_);
    CHECK("against growing: inside only", fc(fd, F_ADD_SEALS, SEAL_GROW) == 0 && pwr(fd, "in", 2, 8) == 2 &&
          pwr(fd, "out", 3, 1 << 20) == -EPERM_F && alloc_at(fd, 0, (1 << 20) + 1) == -EPERM_F &&
          alloc_at(fd, 0, 1 << 20) == 0);
    CHECK("against writing: pread only", fc(fd, F_ADD_SEALS, SEAL_WRITE) == 0 && pwr(fd, "no", 2, 8) == -EPERM_F &&
          prd(fd, buf, 2, 8) == 2 && !memcmp(buf, "in", 2));
    cl(fd);
}

/* Bytes of memory the machine has free, the file cache's included */
static long free_bytes(void)
{
    uint64_t si[14] = { 0 };                        /* Linux's struct sysinfo; freeram is the sixth word */
    return SC(179 /* sysinfo */, si, 0, 0, 0) ? -1 : (long)si[5];
}

static int put_at(int fd, long off, const char *text)
{
    return SC(NR_lseek, fd, off, 0, 0) == off && wr(fd, text, 4) == 4;
}

static int has_at(int fd, long off, const char *text)
{
    char b[4];
    return SC(NR_lseek, fd, off, 0, 0) == off && rd(fd, b, 4) == 4 && !memcmp(b, text, 4);
}

#define GB (1l << 30)
#define TB (1l << 40)
#define EATEN (64l << 20)

/* A file far larger than memory: only what is touched takes pages, and all of them come back */
static void sparse_memory(void)
{
    static const long at_off[4] = { 0, 300l << 20, 600l << 20, GB - 4096 };
    long before = free_bytes();
    int fd = (int)SC(NR_memfd_create, "sparse", 0, 0, 0);
    CHECK("a memfd of 1 GB", SC(NR_ftruncate, fd, GB, 0, 0) == 0 && size_of(fd) == GB);
    long at = map(fd, GB, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, 0);
    CHECK("is mapped whole", at > 0);
    volatile char *m = (volatile char *)at;
    for (int i = 0; at > 0 && i < 4; i++) m[at_off[i]] = (char)(i + 1);
    long used = before - free_bytes();
    CHECK("four pages touched far apart take little more than four pages", at > 0 && used >= 4 * 4096 && used < 256 * 1024);
    int s[2], got[8], flags, ok = 1;
    unsigned n;
    char text[64];
    pair(SOCK_STREAM, s);
    send_fds(s[0], "big", &fd, 1);
    recv_fds(s[1], text, got, 1, &n, &flags);
    long view = n == 1 ? map(got[0], 4096, PROT_READ_, MAP_SHARED_, at_off[2]) : -1;
    CHECK("passed over a socket, a mapping at 600 MB sees it", view > 0 && *(volatile char *)view == 3);
    unmap(view, 4096);
    cl(got[0]);
    cl(s[0]);
    cl(s[1]);

    /* the tree of tables grows above what is there */
    CHECK("grown to 1 TB, written near its end", SC(NR_ftruncate, fd, TB, 0, 0) == 0 && size_of(fd) == TB &&
          put_at(fd, TB - 4, "tail") && has_at(fd, TB - 4, "tail") && has_at(fd, TB / 2, "\0\0\0\0"));
    for (int i = 0; at > 0 && i < 4; i++) {
        char c = 0;
        ok &= SC(NR_lseek, fd, at_off[i], 0, 0) == at_off[i] && rd(fd, &c, 1) == 1 && c == i + 1;
    }
    CHECK("what was there before stays", at > 0 && ok);
    view = map(fd, 4096, PROT_READ_, MAP_SHARED_, TB - 4096);
    CHECK("and it is mapped at an offset of 1 TB", view > 0 && !memcmp((char *)view + 4092, "tail", 4));
    unmap(view, 4096);
    CHECK("shrunk and grown again, it reads zeros", SC(NR_ftruncate, fd, 4096, 0, 0) == 0 &&
          SC(NR_ftruncate, fd, TB, 0, 0) == 0 && has_at(fd, 600l << 20, "\0\0\0\0") && has_at(fd, TB - 4, "\0\0\0\0"));

    CHECK("the largest sizes and positions", SC(NR_ftruncate, fd, INT64_MAX, 0, 0) == 0 && size_of(fd) == INT64_MAX &&
          SC(NR_ftruncate, fd, -1, 0, 0) == -EINVAL_ && put_at(fd, INT64_MAX - 4, "last") && has_at(fd, INT64_MAX - 4, "last"));
    CHECK("and nothing past them", wr(fd, "x", 1) == -EFBIG_ && SC(NR_lseek, fd, 1, 1, 0) == -EINVAL_ &&
          SC(NR_lseek, fd, 1, 2, 0) == -EINVAL_ && map(fd, 8192, PROT_READ_, MAP_SHARED_, INT64_MAX - 4095) == -EINVAL_);
    unmap(at, GB);
    cl(fd);
    CHECK("all of it comes back", before - free_bytes() < 256 * 1024);
}

/* Touches the last EATEN bytes of the memfd on fd 3 */
static int eater(void)
{
    long size = SC(NR_lseek, 3, 0, 2, 0);
    long at = map(3, EATEN, PROT_READ_ | PROT_WRITE_, MAP_SHARED_, size - EATEN);
    if (at < 0) return 1;
    for (long o = 0; o < EATEN; o += 4096) ((volatile char *)at)[o] = 1;
    return 2;
}

/* Without permissions, writes into the memfd on fd 3, which is 1 GB, until refused */
static int hoarder(void)
{
    static char block[65536];
    long n, total = 0;
    while (total < GB && (n = wr(3, block, sizeof(block))) > 0) total += n;
    return n == -ENOSPC_ && total > 255l << 20 && total <= 256l << 20 ? 0 : 1;
}

/* What bounds a memfd: the pool's reserve, and for a restricted process a size */
static void full_memory(void)
{
    static char block[65536];
    memset(block, 5, sizeof(block));
    int s[2];
    pair(SOCK_STREAM, s);
    long before = free_bytes();
    int fd = (int)SC(NR_memfd_create, "full", 0, 0, 0);
    if (before > 600l << 20) {
        SC(NR_ftruncate, fd, GB, 0, 0);
        int pid = start("hoarder", s[1], fd, -1, C3_SPAWN_NO_PERMS, 0);
        CHECK("without permissions, a memfd takes 256 MB and no more", pid > 0 && ended(pid) == 0);
        SC(NR_ftruncate, fd, 0, 0, 0);
        SC(NR_lseek, fd, 0, 0, 0);
    }
    long n, total = 0;
    while ((n = wr(fd, block, sizeof(block))) > 0) total += n;
    CHECK("filled until there is no more: -ENOSPC", n == -ENOSPC_ && total > before / 2 && total == size_of(fd));
    /* room for a program to start, which then touches more than that */
    CHECK("a part is cut off and its end made long again", SC(NR_ftruncate, fd, total - (8 << 20), 0, 0) == 0 &&
          SC(NR_ftruncate, fd, total + EATEN, 0, 0) == 0);
    int pid = start("eater", s[1], fd, -1, 0, 0);
    CHECK("a program that goes on touching it is ended as out of memory", pid > 0 && ended(pid) == 9);
    cl(fd);
    CHECK("and the whole of it comes back", before - free_bytes() < 2 << 20);
    cl(s[0]);
    cl(s[1]);
}

enum { NR_fchmod = 52, NR_fstatfs = 44, NR_prctl = 167, NR_sendfile = 71, NR_statx = 291, NR_recvmmsg = 243, NR_sendmmsg = 269 };
enum { PR_SET_NAME = 15, PR_GET_NAME = 16, PR_SET_NO_NEW_PRIVS = 38, MSG_WAITFORONE = 0x10000 };

struct mmsghdr { struct msghdr hdr; uint32_t len; };

static void small_calls(void)
{
    char name[16] = { 0 }, buf[64];
    int s[2];
    CHECK("prctl: a name is kept, and cut at 15", SC(NR_prctl, PR_SET_NAME, "a-very-long-thread-name", 0, 0) == 0 &&
          SC(NR_prctl, PR_GET_NAME, name, 0, 0) == 0 && !memcmp(name, "a-very-long-thr", 16));
    CHECK("prctl: no_new_privs is accepted, an unknown one is not", SC(NR_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0) == 0 &&
          SC(NR_prctl, 12345, 0, 0, 0) == -EINVAL_);

    int file = vfs_open("/tmp/ipctest", VO_READ | VO_WRITE | VO_CREAT | VO_TRUNC);
    vfs_write(file, "0123456789", 10);
    vfs_seek(file, 2, 0);
    pair(SOCK_STREAM, s);
    long off = 4;
    CHECK("sendfile with an offset: the position stays", SC(NR_sendfile, s[0], file, &off, 3) == 3 && off == 7 &&
          vfs_seek(file, 0, 1) == 2 && rd(s[1], buf, sizeof(buf)) == 3 && !memcmp(buf, "456", 3));
    CHECK("sendfile without: from the position, which moves", SC(NR_sendfile, s[0], file, 0, 100) == 8 &&
          vfs_seek(file, 0, 1) == 10 && rd(s[1], buf, sizeof(buf)) == 8 && !memcmp(buf, "23456789", 8) &&
          SC(NR_sendfile, s[0], file, 0, 100) == 0);

    uint64_t x[32];
    memset(x, 0, sizeof(x));
    CHECK("statx of a path and of a descriptor", c3_syscall(NR_statx, -100, (long)"/tmp/ipctest", 0, 0x7ff, (long)x, 0) == 0 &&
          x[5] == 10 && c3_syscall(NR_statx, file, (long)"", 0x1000, 0x7ff, (long)x, 0) == 0 && x[5] == 10);
    uint64_t fsinfo[15] = { 0 };
    CHECK("fstatfs", SC(NR_fstatfs, file, fsinfo, 0, 0) == 0 && fsinfo[0] == 0x0c305f5 && fsinfo[1] > 0);
    CHECK("fchmod changes the mode", SC(NR_fchmod, file, 0600, 0, 0) == 0 &&
          c3_syscall(NR_statx, file, (long)"", 0x1000, 0x7ff, (long)x, 0) == 0 && (((uint16_t *)x)[14] & 0777) == 0600);
    vfs_close(file);
    int ro = vfs_open("/tmp/ipctest", VO_READ);
    CHECK("but not through a descriptor opened for reading", SC(NR_fchmod, ro, 0644, 0, 0) == -EACCES_);
    vfs_close(ro);
    int shared = vfs_open("/tmp/ipctest", VO_READ | VO_WRITE);
    int sv[2], passed_on[8], flags;
    unsigned count;
    char text[64];
    pair(SOCK_STREAM, sv);
    send_fds(sv[0], "own", &shared, 1);
    recv_fds(sv[1], text, passed_on, 1, &count, &flags);
    CHECK("nor through one that was passed on, by either end", count == 1 && SC(NR_fchmod, passed_on[0], 0644, 0, 0) == -EACCES_ &&
          SC(NR_fchmod, shared, 0644, 0, 0) == -EACCES_);
    cl(passed_on[0]);
    vfs_close(shared);
    cl(sv[0]);
    cl(sv[1]);
    vfs_remove("/tmp/ipctest");

    static char got[3][8];
    struct iovec v[3];
    struct mmsghdr m[3];
    int q[2];
    pair(SOCK_SEQPACKET, q);
    memset(m, 0, sizeof(m));
    for (int i = 0; i < 3; i++) {
        v[i] = (struct iovec){ got[i], 8 };
        m[i].hdr.iov = &v[i];
        m[i].hdr.iovlen = 1;
    }
    snd(q[0], "one", 3, 0);
    snd(q[0], "three", 5, 0);
    CHECK("recvmmsg takes what is there", SC(NR_recvmmsg, q[1], m, 3, MSG_WAITFORONE) == 2 && m[0].len == 3 && m[1].len == 5 &&
          !memcmp(got[1], "three", 5));
    static char out[2][8] = { "four", "sixty" };
    struct iovec w[2] = { { out[0], 4 }, { out[1], 5 } };
    struct mmsghdr sm[2];
    memset(sm, 0, sizeof(sm));
    for (int i = 0; i < 2; i++) { sm[i].hdr.iov = &w[i]; sm[i].hdr.iovlen = 1; }
    memset(m, 0, sizeof(m));
    memset(got, 0, sizeof(got));
    for (int i = 0; i < 3; i++) { m[i].hdr.iov = &v[i]; m[i].hdr.iovlen = 1; }
    CHECK("sendmmsg sends each message and its length", SC(NR_sendmmsg, q[0], sm, 2, 0) == 2 && sm[0].len == 4 && sm[1].len == 5);
    CHECK("and they come as two messages", SC(NR_recvmmsg, q[1], m, 3, MSG_WAITFORONE) == 2 && m[0].len == 4 && m[1].len == 5 &&
          !memcmp(got[0], "four", 4) && !memcmp(got[1], "sixty", 5));
    CHECK("netlink is refused as a family that is not there", SC(NR_socket, 16, 3, 0, 0) == -EAFNOSUPPORT_);
    cl(s[0]); cl(s[1]); cl(q[0]); cl(q[1]);
}

#define F_DUPFD_CLOEXEC 1030

/* The table of descriptors grows, up to the limit the process chose */
static void many_descriptors(void)
{
    static int kept[1100];
    static struct c3_pollfd set[300];
    uint64_t lim[2] = { 0 }, more[2] = { 1024, 1024 }, over[2] = { 2000, 2000 }, usual[2] = { 256, 1024 };
    int event = (int)SC(NR_eventfd2, 0, 0, 0, 0), n = 0;
    CHECK("256 descriptors to start with, 1024 to ask for", SC(261, 0, 7, 0, lim) == 0 && lim[0] == 256 && lim[1] == 1024);
    long r;
    while ((r = fc(event, F_DUPFD_, 0)) >= 0) kept[n++] = (int)r;
    CHECK("the soft limit stops at 256", r == -EMFILE_ && n > 240 && kept[n - 1] == 255);
    CHECK("it can be raised, not past the hard one", SC(261, 0, 7, over, 0) == -EPERM_F && SC(261, 0, 7, more, 0) == 0);
    while ((r = fc(event, F_DUPFD_, 0)) >= 0) kept[n++] = (int)r;
    CHECK("and then 1024 are had", r == -EMFILE_ && kept[n - 1] == 1023);
    uint64_t one = 1;
    wr(event, &one, 8);
    for (int i = 0; i < 300; i++) set[i] = (struct c3_pollfd){ kept[n - 1 - i], C3_POLLIN, 0 };
    CHECK("ppoll on 300 high descriptors", c3_poll(set, 300, 0) == 300);
    int ep = (int)SC(NR_close, kept[--n], 0, 0, 0) ? -1 : (int)SC(NR_epoll_create1, 0, 0, 0, 0), added = 0;
    for (int i = 0; i < 300; i++) added += ctl(ep, EPOLL_CTL_ADD, kept[i], EPOLLIN, i) == 0;
    struct epoll_event e;
    CHECK("epoll with 300 entries", ep == 1023 && added == 300 && await(ep, &e, 0) > 0);
    cl(ep);
    while (n) cl(kept[--n]);
    CHECK("F_DUPFD gives the first free one from the number asked for", fc(event, F_DUPFD_, 500) == 500 &&
          fc(event, F_DUPFD_CLOEXEC, 500) == 501 && SC(NR_dup3, event, 900, 0, 0) == 900 && wr(900, &one, 8) == 8);
    cl(500);
    cl(501);
    cl(900);

    /* far more open files than the 64 there is room for at the start, and one of them used from high up */
    int files = 0;
    while (files < 200 && (kept[files] = vfs_open("/etc/passwd", VO_READ)) >= 0) files++;
    char c;
    CHECK("200 files open at once", files == 200 && vfs_read(kept[199], &c, 1) == 1);
    while (files) vfs_close(kept[--files]);

    int s[2], high = -1;
    pair(SOCK_STREAM, s);
    if (SC(NR_dup3, s[1], 700, 0, 0) == 700) high = 700;
    int pid = high < 0 ? -1 : child("echo", high, 0);
    cl(s[1]);
    cl(high);
    CHECK("a high descriptor can be given to a child", pid > 0 && wr(s[0], "hi", 2) == 2 && rd(s[0], &c, 1) == 1);
    SC(NR_shutdown, s[0], 1, 0, 0);
    ended(pid);
    cl(s[0]);
    cl(event);
    SC(261, 0, 7, usual, 0);
}

/* Far more sockets than the 128 there used to be, and more data waiting than the queues may hold together */
static void many_sockets(void)
{
    static int pairs[400][2];
    static char block[16384];
    uint64_t more[2] = { 1024, 1024 }, usual[2] = { 256, 1024 };
    SC(261, 0, 7, more, 0);
    int n = 0;
    while (n < 400 && pair(SOCK_STREAM, pairs[n]) == 0) n++;
    CHECK("400 socket pairs at once", n == 400);
    int sent = 0;
    for (int i = 0; i < n; i++) sent += snd(pairs[i][0], block, sizeof(block), MSG_DONTWAIT) > 0;
    CHECK("when the queues are full together, every empty one still takes a little", sent == n);
    CHECK("but a queue that holds something takes no more", snd(pairs[0][0], block, 1, MSG_DONTWAIT) == -EAGAIN_ &&
          ready(pairs[0][0], C3_POLLOUT, 0) == 0);
    while (rcv(pairs[0][1], block, sizeof(block), MSG_DONTWAIT) > 0) { }
    CHECK("until it is read", ready(pairs[0][0], C3_POLLOUT, 0) == C3_POLLOUT && snd(pairs[0][0], "x", 1, MSG_DONTWAIT) == 1);
    while (n) { n--; cl(pairs[n][0]); cl(pairs[n][1]); }
    SC(261, 0, 7, usual, 0);
}

/* Threads that fill the table at once: every descriptor is given out once */
#define FILLERS 4
#define EACH    200
static char filler_stack[FILLERS][4096] __attribute__((aligned(16)));
static volatile int filler_tid[FILLERS];
static int filled[FILLERS][EACH], filler_event;
static volatile int fill_now;

static void filler(void *arg)
{
    int me = (int)(uintptr_t)arg;
    while (!fill_now) nap(1);
    for (int i = 0; i < EACH; i++) filled[me][i] = (int)fc(filler_event, F_DUPFD_, 0);
}

static void threads_fill_the_table(void)
{
    static char seen[1024];
    uint64_t more[2] = { 1024, 1024 }, usual[2] = { 256, 1024 };
    SC(261, 0, 7, more, 0);
    filler_event = (int)SC(NR_eventfd2, 0, 0, 0, 0);
    fill_now = 0;
    int started = 0;
    for (int t = 0; t < FILLERS; t++)
        started += clone_on(filler_stack[t], sizeof(filler_stack[t]), &filler_tid[t], filler, (void *)(uintptr_t)t) > 0;
    fill_now = 1;
    for (int t = 0; t < FILLERS; t++)
        for (int i = 0; i < 2000 && filler_tid[t]; i++) nap(5);
    memset(seen, 0, sizeof(seen));
    int good = 0;
    for (int t = 0; t < FILLERS; t++)
        for (int i = 0; i < EACH; i++) {
            int fd = filled[t][i];
            if (fd >= 0 && fd < 1024 && !seen[fd]++) good++;
        }
    CHECK("four threads fill the table: each descriptor once", started == FILLERS && good == FILLERS * EACH);
    uint64_t one = 1;
    int usable = 0;
    for (int fd = 0; fd < 1024; fd++)
        if (seen[fd]) { usable += wr(fd, &one, 8) == 8; cl(fd); }
    CHECK("and each of them is the object", usable == FILLERS * EACH);
    cl(filler_event);
    SC(261, 0, 7, usual, 0);
}

static void restricted(void)
{
    char buf[16];
    int s[2];
    pair(SOCK_STREAM, s);
    int pid = child("noperm", s[1], C3_SPAWN_NO_PERMS);
    cl(s[1]);
    CHECK("without permissions: a socket it was given works, a new one is refused",
          pid > 0 && wr(s[0], "go", 2) == 2 && rd(s[0], buf, sizeof(buf)) == 2 && ended(pid) == 0);
    cl(s[0]);
}

/* The best of several rounds: the machine may be busy */
static void bench(void)
{
    enum { N = 20000, ROUNDS = 8 };
    int p[2];
    uint64_t one = 1;
    pipe2(p, 0);
    int event = (int)SC(NR_eventfd2, 0, 0, 0, 0);
    int fds[2][2] = { { p[0], p[1] }, { event, event } };
    for (int k = 0; k < 2; k++) {
        uint64_t best = ~0ull;
        for (int r = 0; r < ROUNDS; r++) {
            uint64_t start = c3_counter();
            for (int i = 0; i < N; i++) { wr(fds[k][1], &one, 8); rd(fds[k][0], &one, 8); }
            uint64_t took = c3_counter() - start;
            if (took < best) best = took;
        }
        printf("bench %s: %u counts for %u rounds\n", k ? "eventfd" : "pipe", (unsigned)best, (unsigned)N);
    }
}

int main(int argc, char **argv)
{
    static char buf[4096];
    long n;
    int s[2];
    if (argc > 1 && !strcmp(argv[1], "echo")) {
        while ((n = rd(0, buf, sizeof(buf))) > 0)
            if (wr(1, buf, (size_t)n) != n) return 1;
        return n != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "noperm")) {
        if (pair(SOCK_STREAM, s) != -EPERM_) return 1;
        return !((n = rd(0, buf, sizeof(buf))) == 2 && wr(1, buf, 2) == 2);
    }
    if (argc > 1 && !strcmp(argv[1], "receive")) return receive();
    if (argc > 1 && !strcmp(argv[1], "mapper")) return mapper();
    if (argc > 1 && !strcmp(argv[1], "boxed")) return boxed();
    if (argc > 1 && !strcmp(argv[1], "greedy")) return greedy();
    if (argc > 1 && !strcmp(argv[1], "hoarder")) return hoarder();
    if (argc > 1 && !strcmp(argv[1], "eater")) return eater();
    if (argc > 1 && !strcmp(argv[1], "player")) return player();
    if (argc > 1 && !strcmp(argv[1], "give-one")) {                /* a pipe of its own, then what comes out of it */
        int p[2];
        if (pipe2(p, 0) || send_fds(0, "here", &p[1], 1) != 4) return 1;
        cl(p[1]);
        return !(rd(p[0], buf, sizeof(buf)) == 4 && !memcmp(buf, "back", 4));
    }
    if (argc > 1 && !strcmp(argv[1], "receive-one")) {
        char text[64];
        int got[8], flags;
        unsigned count;
        if (recv_fds(0, text, got, 8, &count, &flags) != 4 || count != 1) return 1;
        return wr(got[0], "back", 4) != 4;
    }
    if (argc > 1 && !strcmp(argv[1], "bench")) { bench(); return 0; }
    stream();
    packets();
    names();
    echo();
    passing();
    flags_of_descriptors();
    between_children();
    memory_files();
    mapping();
    positional();
    sparse_memory();
    full_memory();
    held_page();
    small_calls();
    boxed_memory();
    epolls();
    limits();
    many_descriptors();
    many_sockets();
    threads_fill_the_table();
    restricted();
    printf(bad ? "ipctest: %d failed\n" : "ipctest: all passed\n", bad);
    return bad;
}
