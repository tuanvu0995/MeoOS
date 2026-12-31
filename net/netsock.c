/* Socket calls that the calling task can be ended in (net/netsock.h).
 *
 * Why: lwIP is written for callers that always come back. A task that is ended (task_kill) in the middle of a
 * socket call can leave behind
 *   - a pointer in lwIP to a message on its stack: a blocking connect, send, close or shutdown parks one
 *     (conn->current_msg) while it waits for the network, and the TCP/IP task writes to it later;
 *   - an entry on its stack in lwIP's list of waiting select calls;
 *   - a packet or a new connection that it had just taken out of a mailbox and nobody else knows about.
 * (The core lock itself is covered in net/sys_arch.c.)
 *
 * How: every call here runs inside a no-kill section (kernel/sched.c), so a kill is carried out when the call
 * returns, never inside lwIP. That alone would let a call that waits hold its task up without limit, so no
 * call here waits inside lwIP for longer than SLICE: a wait is a non-blocking attempt plus lwip_select()
 * with a timeout, repeated. After each slice a caller with a kill pending gives up with EINTR, leaving
 * nothing half done: a connect that has not finished stays the socket's business (it is non-blocking and is
 * undone by the close), a send has handed over whole pieces only. The task then ends at the end of the call.
 *
 * Cost: a task that waits here wakes up once per SLICE to look for a pending kill, and a kill takes effect
 * after SLICE at the latest. close and shutdown are not sliced: lwIP bounds them itself (20 s, usually no
 * wait at all), and half a close cannot be left behind. */
#include "net.h"
#include "netsock.h"
#include "netmem.h"
#include "firewall.h"
#include "netapi.h"
#include "ksync.h"
#include "smp.h"
#include "lwip/errno.h"
#include "lwip/api.h"
#include "lwip/priv/sockets_priv.h"
#include "poll.h"
#include "signal.h"

#define SLICE 500               /* ms */

static bool nonblocking(int fd) { return (lwip_fcntl(fd, F_GETFL, 0) & O_NONBLOCK) != 0; }

/* SO_RCVTIMEO or SO_SNDTIMEO of the socket in ms; 0 = none */
static uint32_t timeout_of(int fd, int option)
{
    struct timeval tv = { 0, 0 };
    socklen_t len = sizeof(tv);
    if (lwip_getsockopt(fd, SOL_SOCKET, option, &tv, &len)) return 0;
    return (uint32_t)tv.tv_sec * 1000 + (uint32_t)tv.tv_usec / 1000;
}

/* Wait until the socket can be read (or written), has failed, or 'ms' have passed */
static void wait_ready(int fd, bool write, uint32_t ms)
{
    fd_set ready, failed;
    struct timeval tv = { (long)(ms / 1000), (long)(ms % 1000) * 1000 };
    FD_ZERO(&ready); FD_SET(fd, &ready);
    FD_ZERO(&failed); FD_SET(fd, &failed);
    lwip_select(fd + 1, write ? NULL : &ready, write ? &ready : NULL, &failed, &tv);
}

/* One more slice of a wait that began at 'start' and may last 'limit' ms (0 = for ever). False, with errno
 * set, when the wait is over: the time is up (EWOULDBLOCK) or the caller is being ended (EINTR). */
static bool wait_more(int fd, bool write, uint32_t start, uint32_t limit)
{
    uint32_t slice = SLICE, gone = ticks - start;
    if (task_kill_pending() || signal_pending()) {
        if (limit && signal_pending()) signal_no_restart();    /* as Linux: a socket with a timeout */
        errno = EINTR;
        return false;
    }
    if (limit) {
        if (gone >= limit) { errno = EWOULDBLOCK; return false; }
        if (limit - gone < slice) slice = limit - gone;
    }
    wait_ready(fd, write, slice);
    return true;
}

static bool would_block(void) { return errno == EWOULDBLOCK || errno == EAGAIN; }

/* ---- closing on behalf of somebody who must not wait ----
 * lwip_close() waits until lwIP has finished the close, in the worst case 20 s (a peer that does not take the
 * rest of the data). The task that collects dead tasks closes the sockets they left, and must never wait:
 * everything that ends is cleaned up by it. Cutting the connection instead (linger 0) would not wait, but it
 * throws away what a program wrote just before it ended normally, so that is not done.
 *
 * net_close_async() only notes the socket's number: no wait, no loop, no task is created there (the caller may
 * be in the middle of collecting tasks, or of creating one). net_close_retry() starts a short-lived task,
 * "netclose", that closes what is noted in the normal way. It is called right after a process's close() (the
 * other side must see the end now, however busy the system is), by the reaper after it has collected dead
 * tasks and once a second (a slot is likely to be free then, and nothing is in a hurry), and when a socket is wanted and none is free. If the task cannot be created, the notes stay for the next call.
 * The notes, the count and the task's identity change only inside arch_irq_save sections: a socket noted
 * while netclose decides to end is either seen by it or leaves the count non-zero for the next retry, and two
 * callers cannot both start a task. Whether one exists is asked of the scheduler (id and serial), not kept in a
 * flag that a netclose ended from outside would leave set for ever; and it takes a note and closes the socket
 * in one no-kill section, so no number is lost with it. netclose gets nothing but socket numbers. */
static uint8_t to_close[MEMP_NUM_NETCONN];
static volatile int to_close_count;
static int closer_id;                           /* 0: none was started, or it has decided to end */
static uint32_t closer_serial;

static void closer_task(void *arg)
{
    for (;;) {
        int fd = -1;
        task_nokill_enter();
        irq_state_t f = arch_irq_save();
        for (int i = 0; i < MEMP_NUM_NETCONN && fd < 0; i++)
            if (to_close[i]) { to_close[i] = 0; to_close_count--; fd = i; }     /* lwIP reuses the number only after the close */
        if (fd < 0) closer_id = 0;
        arch_irq_restore(f);
        if (fd >= 0) net_close(fd);
        task_nokill_leave();
        if (fd < 0) return;
    }
}

void net_close_async(int fd)
{
    if (fd < 0 || fd >= MEMP_NUM_NETCONN) return;
    irq_state_t f = arch_irq_save();
    if (!to_close[fd]) { to_close[fd] = 1; to_close_count++; }
    arch_irq_restore(f);
}

void net_close_retry(void)
{
    if (!to_close_count) return;                /* the usual case: one read */
    irq_state_t f = arch_irq_save();            /* the task must not run before its identity is recorded */
    if (to_close_count > 0 && !(closer_id && task_alive(closer_id, closer_serial))) {
        int id = task_create("netclose", closer_task, NULL, 8192, 2, NULL);
        closer_id = id > 0 ? id : 0;            /* no task slot now: the notes stay, the next call tries again */
        if (id > 0) closer_serial = tasks[id].serial;
    }
    arch_irq_restore(f);
}

/* ---- telling ppoll() ----
 * lwIP reports every change of a socket through the callback of its netconn. Ours runs lwIP's and then
 * poll_notify() with the netconn. An accepted connection gets the callback of the socket that listened, so
 * wrapping it when a socket is made covers all. */
static netconn_callback lwip_event;         /* lwIP's own, the same for every socket */

static void socket_event(struct netconn *conn, enum netconn_evt event, u16_t len)
{
    lwip_event(conn, event, len);
    poll_notify(conn);
}

static void watch_events(int fd)
{
    struct lwip_sock *s = lwip_socket_dbg_get_socket(fd);
    if (!s || !s->conn || s->conn->callback == socket_event) return;
    lwip_event = s->conn->callback;
    smp_mb();                               /* the network task may call the new one at once */
    s->conn->callback = socket_event;
}

const void *net_poll_key(int fd)
{
    struct lwip_sock *s = lwip_socket_dbg_get_socket(fd);
    return s ? s->conn : NULL;
}

int net_socket(int domain, int type, int protocol)
{
    int fd;
    task_nokill_enter();
    /* no socket free while some are still waiting to be closed for others: give that a moment (half a second at most) */
    for (int tries = 0; (fd = lwip_socket(domain, type, protocol)) < 0 && to_close_count && tries < 50 && !task_kill_pending(); tries++) {
        net_close_retry();
        task_sleep(10);
    }
    if (fd >= 0) watch_events(fd);
    task_nokill_leave();
    return fd;
}

long net_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fromlen)
{
    long r;
    task_nokill_enter();
    bool wait = !(flags & MSG_DONTWAIT) && !nonblocking(fd);
    uint32_t start = ticks, limit = wait ? timeout_of(fd, SO_RCVTIMEO) : 0;
    for (;;) {
        r = lwip_recvfrom(fd, buf, n, flags | MSG_DONTWAIT, from, fromlen);
        if (r >= 0 || !would_block() || !wait || !wait_more(fd, false, start, limit)) break;
    }
    task_nokill_leave();
    return r;
}

long net_recv(int fd, void *buf, size_t n, int flags) { return net_recvfrom(fd, buf, n, flags, NULL, NULL); }

/* A stream takes the data in pieces: like lwIP's blocking send this goes on until all of it is handed over,
 * and returns less only when the time (SO_SNDTIMEO) is up or the connection failed after a part was sent. */
long net_sendto(int fd, const void *data, size_t n, int flags, const struct sockaddr *to, socklen_t tolen)
{
    long r, done = 0;
    task_nokill_enter();
    bool wait = !(flags & MSG_DONTWAIT) && !nonblocking(fd);
    uint32_t start = ticks, limit = wait ? timeout_of(fd, SO_SNDTIMEO) : 0;
    for (;;) {
        /* The stack is short of memory: take no more until some of it is free, so that what arrives (the
         * acknowledgements that free it) still finds room */
        if (netmem_tight()) {
            if (!wait) { errno = EWOULDBLOCK; r = -1; break; }
            if (task_kill_pending() || (limit && ticks - start >= limit)) { r = -1; errno = EWOULDBLOCK; break; }
            task_sleep(5);
            continue;
        }
        r = lwip_sendto(fd, (const char *)data + done, n - (size_t)done, flags | MSG_DONTWAIT, to, tolen);
        if (r > 0) done += r;
        if ((size_t)done >= n || !wait) break;
        if (r < 0 && !would_block()) break;
        if (!wait_more(fd, true, start, limit)) { r = -1; break; }
    }
    task_nokill_leave();
    return done > 0 ? done : r;
}

long net_send(int fd, const void *data, size_t n, int flags) { return net_sendto(fd, data, n, flags, NULL, 0); }

/* A blocking connect is done as a non-blocking one plus a wait, so that lwIP keeps no pointer to this task's
 * stack while the answer is on its way. The wait ends when lwIP gives up (TCP_SYNMAXRTX, net/lwipopts.h:
 * ETIMEDOUT), or earlier after the socket's SO_SNDTIMEO: then errno is EINPROGRESS, as on Linux, and the attempt
 * goes on until the socket is closed. A signal or a kill ends the wait with EINTR. */
int net_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    task_nokill_enter();
    int on = 1, off = 0;
    bool was_nonblocking = nonblocking(fd);
    if (!was_nonblocking) lwip_ioctl(fd, FIONBIO, &on);
    int r = lwip_connect(fd, addr, len);
    if (r && errno == EINPROGRESS && !was_nonblocking) {
        uint32_t start = ticks, limit = timeout_of(fd, SO_SNDTIMEO);
        for (;;) {
            fd_set ready, failed;
            struct timeval none = { 0, 0 };
            if (!wait_more(fd, true, start, limit)) {           /* the close undoes what was started */
                if (would_block()) errno = EINPROGRESS;
                break;
            }
            FD_ZERO(&ready); FD_SET(fd, &ready);
            FD_ZERO(&failed); FD_SET(fd, &failed);
            if (lwip_select(fd + 1, NULL, &ready, &failed, &none) <= 0) continue;
            int err = 0;
            socklen_t el = sizeof(err);
            lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
            /* "aborted" is how lwIP says that its retries ran out */
            if (err) errno = err == ECONNABORTED ? ETIMEDOUT : err; else r = 0;
            break;
        }
    }
    int saved = errno;
    if (!was_nonblocking) lwip_ioctl(fd, FIONBIO, &off);
    errno = saved;
    task_nokill_leave();
    return r;
}

/* Waits for a connection in slices and takes it without waiting again. Looking whether one is there and taking
 * it are one step under a lock: otherwise a second task accepting on the same socket could take the connection
 * in between, and the first would wait inside lwIP, where it cannot be ended. The lock is held for that step
 * only, never across a wait. */
static struct rmutex accept_lock = RMUTEX_INIT;

int net_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
    int r = -1;
    task_nokill_enter();
    bool wait = !nonblocking(fd);
    uint32_t start = ticks, limit = wait ? timeout_of(fd, SO_RCVTIMEO) : 0;
    for (;;) {
        fd_set ready;
        struct timeval none = { 0, 0 };
        bool taken = false;
        FD_ZERO(&ready); FD_SET(fd, &ready);
        rmutex_lock(&accept_lock);
        if (!wait || lwip_select(fd + 1, &ready, NULL, NULL, &none) > 0) {
            r = lwip_accept(fd, addr, len);         /* a connection is there, or the socket does not wait */
            taken = true;
        }
        rmutex_unlock(&accept_lock);
        if (taken || !wait_more(fd, false, start, limit)) break;
    }
    task_nokill_leave();
    return r;
}

int net_shutdown(int fd, int how)
{
    task_nokill_enter();
    int r = lwip_shutdown(fd, how);
    task_nokill_leave();
    return r;
}

int net_close(int fd)
{
    task_nokill_enter();
    fw_check_listeners();               /* sees the listener while it is there, and then that it is gone */
    uint32_t ticket = fw_socket_closing(fd);
    int r = lwip_close(fd);
    fw_socket_closed(fd, ticket);
    fw_check_listeners();
    task_nokill_leave();
    return r;
}
