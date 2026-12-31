/* The SSH library's port functions (include/ssh.h) on a POSIX system, for the host tests. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "ssh.h"

int ssh_port_send(int fd, const void *data, size_t n)
{
    for (;;) {
        ssize_t r = send(fd, data, n, 0);       /* blocking, bounded by SO_SNDTIMEO */
        if (r < 0 && errno == EINTR) continue;
        return (int)r;
    }
}

int ssh_port_recv(int fd, void *buf, size_t n)
{
    ssize_t r = recv(fd, buf, n, MSG_DONTWAIT);
    if (r > 0) return (int)r;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;                                  /* closed by the peer, or an error */
}

uint32_t ssh_port_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

void ssh_port_sleep(uint32_t ms) { usleep(ms * 1000); }

void ssh_port_random(void *out, size_t n)
{
    static int fd = -1;
    if (fd < 0) fd = open("/dev/urandom", O_RDONLY);
    for (size_t got = 0; got < n; ) {
        ssize_t r = fd < 0 ? -1 : read(fd, (char *)out + got, n - got);
        if (r <= 0) abort();                    /* never go on without random bytes */
        got += (size_t)r;
    }
}
