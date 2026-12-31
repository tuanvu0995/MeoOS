/* What the SSH library (lib/ssh/, include/ssh.h) needs from its surroundings, for code that is linked
 * into the kernel image: sockets straight on lwIP, the tick counter, the scheduler and the kernel's
 * random number generator. A program that runs as a process brings its own five functions. */
#include "net.h"
#include "ssh.h"
#include "lwip/sockets.h"
#include "netsock.h"
#include "lwip/errno.h"

int ssh_port_send(int fd, const void *data, size_t n)
{
    return (int)net_send(fd, data, n, 0);          /* waits at most as long as the socket's SO_SNDTIMEO */
}

int ssh_port_recv(int fd, void *buf, size_t n)
{
    int r = (int)net_recv(fd, buf, n, MSG_DONTWAIT);
    if (r > 0) return r;
    if (r < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) return 0;
    return -1;                                      /* closed by the peer, or an error */
}

uint32_t ssh_port_ms(void) { return ticks; }        /* TICK_HZ is 1000 */
void ssh_port_sleep(uint32_t ms) { task_sleep(ms); }
/* random_bytes() waits until the generator is seeded with hardware entropy and never falls back */
void ssh_port_random(void *out, size_t n) { random_bytes(out, n); }
