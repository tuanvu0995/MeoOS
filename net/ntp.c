/* SNTP client (RFC 4330): the "timesync" service sets the wall clock, "ntpdate" sets it once.
 *
 * SNTP is not authenticated. What this client can and does check: the reply comes from the address
 * and port that were asked (the socket is connected), it echoes the random 64-bit value sent as the
 * transmit timestamp (so an off-path attacker cannot forge it), it is a server reply from a
 * synchronized server, and the time is plausible. Somebody who can read and answer the packets on
 * the path can still lie about the time; see docs/system/time.md.
 *
 * The switch "Set time automatically" is the setting "time.auto": while it is off the service sets nothing.
 * The server is the one of /etc/ntp.conf; System Settings changes it with time_server_set(). */
#include "net.h"
#include "vfs.h"
#include "clock.h"
#include "settings.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "../kernel/svc.h"
#include "lwip/sockets.h"
#include "netsock.h"
#include "lwip/netif.h"

#define NTP_CONF        "/etc/ntp.conf"
#define NTP_DEFAULT     "pool.ntp.org"
#define NTP_PORT        123
#define NTP_UNIX_DELTA  2208988800u         /* seconds from 1900 to 1970 */
#define NTP_TIMEOUT_S   3
#define NTP_RETRY_MIN_S 10                  /* after a failed round: 10 s, 20 s, 40 s ... at most 30 min */
#define NTP_RETRY_MAX_S 1800
#define USAGE (-2)

static volatile int sync_state = TIME_SYNC_IDLE;        /* for System Settings: what the last run came to */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* An NTP timestamp (seconds since 1900 and a binary fraction) as Unix microseconds.
 * The 32-bit seconds wrap in 2036: values in the lower half belong to the next era. */
static uint64_t ntp_to_unix_us(const uint8_t *p)
{
    uint64_t sec = be32(p);
    if (sec < 0x80000000u) sec += 0x100000000ull;
    return (sec - NTP_UNIX_DELTA) * 1000000u + (((uint64_t)be32(p + 4) * 1000000u) >> 32);
}

int ntp_query(const char *server, uint64_t *epoch_us, char *err, int errmax)
{
    char host[64];
    uint8_t pkt[48], nonce[8];
    uint32_t addr, port = NTP_PORT;
    if (strlen(server) >= sizeof(host)) { ksnprintf(err, (size_t)errmax, "server name too long"); return -1; }
    strlcpy(host, server, sizeof(host));
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = 0;
        if (!parse_u32(colon + 1, &port) || !port || port > 65535) { ksnprintf(err, (size_t)errmax, "bad port"); return -1; }
    }
    if (!host[0] || !net_resolve(host, &addr)) { ksnprintf(err, (size_t)errmax, "cannot resolve '%s'", host); return -1; }

    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = lwip_htons((uint16_t)port);
    to.sin_addr.s_addr = addr;
    int s = net_socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval tv = { NTP_TIMEOUT_S, 0 };
    /* connected: lwIP drops datagrams from any other address or port */
    if (s < 0 || lwip_setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) || net_connect(s, (struct sockaddr *)&to, sizeof(to))) {
        ksnprintf(err, (size_t)errmax, "cannot open a UDP socket");
        if (s >= 0) net_close(s);
        return -1;
    }
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 4 << 3 | 3;                    /* no leap warning, version 4, mode 3 = client */
    random_bytes(nonce, sizeof(nonce));     /* instead of our time: nobody learns it, nobody can guess it */
    memcpy(pkt + 40, nonce, 8);
    uint64_t sent = platform_time_us(), got = 0;
    int rc = -1;
    if (net_send(s, pkt, sizeof(pkt), 0) != (int)sizeof(pkt)) {
        ksnprintf(err, (size_t)errmax, "cannot send to %s", host);
    } else {
        ksnprintf(err, (size_t)errmax, "no answer from %s", host);
        /* wrong or stale datagrams are skipped until the time is up */
        while ((got = platform_time_us()) - sent < NTP_TIMEOUT_S * 1000000u) {
            int n = net_recv(s, pkt, sizeof(pkt), 0);
            got = platform_time_us();
            if (n < 0) break;
            if (n < (int)sizeof(pkt) || memcmp(pkt + 24, nonce, 8)) continue;      /* origin must echo our value */
            unsigned li = pkt[0] >> 6, version = pkt[0] >> 3 & 7, mode = pkt[0] & 7, stratum = pkt[1];
            if (mode != 4 || version < 3 || version > 4) { ksnprintf(err, (size_t)errmax, "%s sent a malformed reply", host); break; }
            if (stratum == 0) { ksnprintf(err, (size_t)errmax, "%s refused (kiss of death)", host); break; }
            if (li == 3 || stratum > 15) { ksnprintf(err, (size_t)errmax, "%s is not synchronized", host); break; }
            uint64_t rx = ntp_to_unix_us(pkt + 32), tx = ntp_to_unix_us(pkt + 40);
            if (!be32(pkt + 40) || tx < (uint64_t)TIME_MIN_SANE * 1000000u || tx >= (uint64_t)TIME_MAX_SANE * 1000000u) {
                ksnprintf(err, (size_t)errmax, "%s sent an implausible time", host);
                break;
            }
            /* The reply left the server at tx; half of the time on the wire has passed since then */
            uint64_t round = got - sent, held = tx >= rx && tx - rx < round ? tx - rx : 0;
            *epoch_us = tx + (round - held) / 2;
            rc = 0;
            break;
        }
    }
    net_close(s);
    return rc;
}

/* The server is the first word of the first line that is not a comment; "server" in front is allowed */
static void read_conf(char *server, int max)
{
    char buf[256];
    int fd = vfs_open(NTP_CONF, VO_READ), n = 0;
    if (fd >= 0) { n = vfs_read(fd, buf, sizeof(buf) - 1); vfs_close(fd); }
    buf[n > 0 ? n : 0] = 0;
    strlcpy(server, NTP_DEFAULT, (size_t)max);
    for (char *line = buf, *next; *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0; else next = line + strlen(line);
        line += strspn(line, " \t");
        if (!strncmp(line, "server", 6) && (line[6] == ' ' || line[6] == '\t')) line += 6 + strspn(line + 6, " \t");
        line[strcspn(line, " \t\r#")] = 0;
        if (*line) { strlcpy(server, line, (size_t)max); return; }
    }
}

/* Set the clock and describe the step: "2026-12-18 03:53:02 UTC (clock was 2 ms behind)" */
static void apply(uint64_t us, char *msg, int max)
{
    uint64_t old = time_now_us();
    struct datetime d;
    time_set_us(us);
    time_to_date((uint32_t)(us / 1000000u), &d);
    int n = ksnprintf(msg, (size_t)max, "%u-%02u-%02u %02u:%02u:%02u UTC", (unsigned)d.year, (unsigned)d.month, (unsigned)d.day,
                      (unsigned)d.hour, (unsigned)d.minute, (unsigned)d.second);
    if (!old || n >= max) return;
    uint64_t diff = us > old ? us - old : old - us;
    if (diff < 10000000u) ksnprintf(msg + n, (size_t)(max - n), " (clock was %u ms %s)", (unsigned)(diff / 1000), us >= old ? "behind" : "ahead");
    else ksnprintf(msg + n, (size_t)(max - n), " (clock was %u s %s)", (unsigned)(diff / 1000000u), us >= old ? "behind" : "ahead");
}

static bool network_up(void)
{
    for (struct netif *n = netif_list; n; n = n->next)      /* read-only peek, as ifconfig does */
        if (netif_is_up(n) && netif_is_link_up(n) && !ip4_addr_isany_val(*netif_ip4_addr(n)) && !ip4_addr_isloopback(netif_ip4_addr(n)))
            return true;
    return false;
}

static bool automatic(void) { return setting_get_int("time.auto", 1) != 0; }

int time_sync_state(void) { return sync_state; }

/* Restarting, not starting: a run that waits to try again (up to 30 minutes) is to ask at once */
void time_sync_now(void)
{
    int err;
    if (!automatic()) return;
    sync_state = TIME_SYNC_RUNNING;
    if (svc_request(SVC_RESTART, "timesync", &err)) sync_state = TIME_SYNC_FAILED;
}

/* "host" or "host:port": the characters of a host name or an IPv4 address, and short enough for read_conf() */
static bool server_ok(const char *s)
{
    size_t n = strlen(s);
    if (n >= 64) return false;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') ||
              s[i] == '.' || s[i] == '-' || s[i] == ':')) return false;
    return true;
}

/* Write the server into /etc/ntp.conf ("" = the default) and ask it. The file is root's, and the caller may be
 * the program of any signed-in user, who can set the clock by hand as well. 0 or -1. */
int time_server_set(const char *server)
{
    char text[160];
    if (!server_ok(server)) return -1;
    int n = ksnprintf(text, sizeof(text), "# NTP server that timesync asks for the time: host or host:port\n%s\n",
                      *server ? server : NTP_DEFAULT);
    uint16_t uid = current_task->uid;
    current_task->uid = 0;
    int r = file_write(NTP_CONF, text, n);
    current_task->uid = uid;
    if (r < 0) return -1;
    time_sync_now();
    return 0;
}

/* The service: a job that init starts at boot and then every six hours (kernel/svc_file.c). It ends as soon
 * as it has set the clock, so no task is left between runs; while it cannot, it stays and tries again. With
 * "Set time automatically" off it ends at once. */
int cmd_timesync(struct tty *t, int argc, char **argv)
{
    char server[64], msg[96];
    uint32_t retry = NTP_RETRY_MIN_S;
    bool failed = false;
    for (;;) {
        uint64_t us;
        if (!network_up()) sync_state = TIME_SYNC_FAILED;
        while (automatic() && !network_up()) task_sleep(1000);
        if (!automatic()) break;
        sync_state = TIME_SYNC_RUNNING;
        read_conf(server, sizeof(server));          /* every time: a changed file needs no restart */
        /* One round: the configured server twice (the first datagram after boot is often lost while
         * the gateway's address is still being looked up), then, only when the default pool is in
         * use, two other public services in case the pool handed out a server that does not answer. */
        static const char *const fallback[] = { "time.google.com", "time.cloudflare.com" };
        const char *from = server;
        int rc = ntp_query(server, &us, msg, sizeof(msg));
        if (rc) rc = ntp_query(server, &us, msg, sizeof(msg));
        for (unsigned i = 0; rc && !strcmp(server, NTP_DEFAULT) && i < sizeof(fallback) / sizeof(fallback[0]); i++) {
            char other[96];
            from = fallback[i];
            rc = ntp_query(from, &us, other, sizeof(other));
        }
        if (!automatic()) break;        /* switched off while we asked: the time may have been set by hand */
        if (!rc) {
            sync_state = TIME_SYNC_OK;
            apply(us, msg, sizeof(msg));
            kprintf("[timesync] time set from %s: %s\n", from, msg);
            return 0;
        }
        /* one line for the first failure of a row, then silence: the kernel log is small */
        if (!failed) kprintf("[timesync] %s, retrying\n", msg);
        failed = true;
        sync_state = TIME_SYNC_FAILED;
        uint32_t i = 0;
        while (i < retry && automatic() && network_up()) { task_sleep(1000); i++; }
        /* the network went away: ask as soon as it is back, e.g. after joining another Wi-Fi network */
        retry = i < retry ? NTP_RETRY_MIN_S : retry * 2 > NTP_RETRY_MAX_S ? NTP_RETRY_MAX_S : retry * 2;
    }
    sync_state = TIME_SYNC_IDLE;
    return 0;
}

int cmd_ntpdate(struct tty *t, int argc, char **argv)
{
    char server[64], msg[96];
    uint64_t us;
    if (argc > 2) return USAGE;
    if (argc == 2) strlcpy(server, argv[1], sizeof(server)); else read_conf(server, sizeof(server));
    if (ntp_query(server, &us, msg, sizeof(msg))) { tprintf(t, "ntpdate: %s\n", msg); return -1; }
    apply(us, msg, sizeof(msg));
    tprintf(t, "ntpdate: time set from %s: %s\n", server, msg);
    return 0;
}
