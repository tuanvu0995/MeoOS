/* Random numbers for the TCP/IP stack (DNS ids and ports, DHCP xid, UDP ports, TCP initial sequence numbers,
 * ping ids): all taken from the kernel CSPRNG (lib/random.c).
 *
 * The stack cannot wait for entropy (it would never send the first DHCP packet), so on a machine without any
 * hardware entropy source it gets values from a weak generator instead and says so once. That only concerns
 * these protocol numbers; keys, salts and nonces use random_bytes()/random_get(), which never fall back. */
#include "kernel.h"

unsigned int net_rand(void)
{
    static bool warned;
    static uint32_t weak;
    unsigned int v;
    if (random_get(&v, sizeof(v)) == 0) return v;
    if (!warned) kprintf("[net] WARNING: no hardware entropy, protocol ids and TCP sequence numbers are predictable\n");
    warned = true;
    weak = (weak ^ (uint32_t)platform_time_us()) * 1664525u + 1013904223u;
    return weak ^ (weak >> 15);
}
