/* What the SSH library (lib/ssh/, include/ssh.h) needs from its surroundings, for a program that runs as a
 * process: the socket system calls, the clock of the C library and getrandom. Part of libssh.a
 * (user/libssh.mk). The kernel image has its own version, net/ssh_port.c.
 */
#include "c3os.h"
#include "c3sys.h"
#include "ssh.h"

enum { SYS_sendto = 206, SYS_recvfrom = 207 };      /* Linux numbers, as in user/lib/net.c */
#define MSG_DONTWAIT 0x40                           /* Linux value, passed through by net/sock_inet.c */
#define EAGAIN       11

int getrandom(void *buf, size_t n, unsigned flags); /* user/lib/net.c */

int ssh_port_send(int fd, const void *data, size_t n)
{
    return (int)c3_syscall(SYS_sendto, fd, (long)data, (long)n, 0, 0, 0);       /* bounded by the socket's send timeout */
}

int ssh_port_recv(int fd, void *buf, size_t n)
{
    long r = c3_syscall(SYS_recvfrom, fd, (long)buf, (long)n, MSG_DONTWAIT, 0, 0);
    if (r > 0) return (int)r;
    return r == -EAGAIN ? 0 : -1;                   /* 0 bytes: closed by the peer */
}

uint32_t ssh_port_ms(void) { return millis(); }
void ssh_port_sleep(uint32_t ms) { sleep_ms(ms); }

/* getrandom() without flags waits until the kernel generator is seeded and never falls back */
void ssh_port_random(void *out, size_t n)
{
    for (size_t got = 0; got < n; ) {
        int r = getrandom((uint8_t *)out + got, n - got, 0);
        if (r > 0) got += (size_t)r;
        else sleep_ms(100);
    }
}
