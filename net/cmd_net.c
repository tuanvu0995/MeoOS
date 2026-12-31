/* Network commands */
#include "net.h"
#include "shell.h"
#include "vfs.h"
#include "netinfo.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "netsock.h"
#include "lwip/icmp.h"
#include "lwip/ip4.h"
#include "lwip/inet_chksum.h"
#include "lwip/dns.h"

#define USAGE (-2)

static const char *ip_text(uint32_t addr, char *buf)
{
    ip4_addr_t ip = { addr };
    return ip4addr_ntoa_r(&ip, buf, 16);
}

static int cmd_ifconfig(struct tty *t, int argc, char **argv)
{
    struct net_info n;
    char ip[16], mask[16], gw[16];
    if (net_info(0, &n) != 0) { tputs(t, "no network interfaces\n"); return 0; }
    for (int i = 0; net_info(i, &n) == 0; i++) {
        tprintf(t, "%s: flags=<%s%s%s> mtu %u  %s%s\n", n.name, n.flags & NET_UP ? "UP" : "DOWN",
                n.flags & NET_LINK ? ",RUNNING" : "", n.flags & NET_DEFAULT ? ",DEFAULT" : "", (unsigned)n.mtu,
                n.type == NET_TYPE_WIFI ? "wifi " : n.type == NET_TYPE_ETHERNET ? "ethernet " : "", n.driver);
        tprintf(t, "        inet %s  netmask %s  gateway %s%s\n", ip_text(n.ip, ip), ip_text(n.netmask, mask),
                ip_text(n.gateway, gw), n.flags & NET_DHCP ? "  (dhcp)" : "");
        tprintf(t, "        ether %02x:%02x:%02x:%02x:%02x:%02x\n", n.mac[0], n.mac[1], n.mac[2], n.mac[3], n.mac[4], n.mac[5]);
        if (n.ssid[0]) tprintf(t, "        ssid \"%s\"  channel %u  signal %d dBm\n", n.ssid, (unsigned)n.channel, (int)n.rssi);
        tprintf(t, "        RX packets %llu  bytes %llu  dropped %u\n", (unsigned long long)n.counters.rx_packets,
                (unsigned long long)n.counters.rx_bytes, (unsigned)n.counters.rx_dropped);
        tprintf(t, "        TX packets %llu  bytes %llu  dropped %u\n", (unsigned long long)n.counters.tx_packets,
                (unsigned long long)n.counters.tx_bytes, (unsigned)n.counters.tx_dropped);
    }
    for (int i = 0; i < 2; i++)
        if (n.dns[i]) tprintf(t, "dns: %s\n", ip_text(n.dns[i], ip));
    /* the summary that status displays read without a lock (netinfo.h) */
    uint32_t st = net_status_flags();
    tprintf(t, "status: %s%s%s\n", st & NET_ST_ONLINE ? "online" : st & NET_ST_LINK ? "no address" : "no link",
            !(st & NET_ST_ONLINE) ? "" : NET_ST_TYPE(st) == NET_TYPE_WIFI ? " (wifi" : NET_ST_TYPE(st) == NET_TYPE_ETHERNET ? " (ethernet" : " (other",
            !(st & NET_ST_ONLINE) ? "" : st & NET_ST_DHCP ? ", dhcp)" : ", static)");
    return 0;
}

static int cmd_nslookup(struct tty *t, int argc, char **argv)
{
    uint32_t addr;
    ip4_addr_t ip;
    if (argc != 2) return USAGE;
    if (!net_resolve(argv[1], &addr)) { tprintf(t, "nslookup: can't resolve '%s'\n", argv[1]); return -1; }
    ip.addr = addr;
    tprintf(t, "Name:    %s\nAddress: %s\n", argv[1], ip4addr_ntoa(&ip));
    return 0;
}

static int cmd_ping(struct tty *t, int argc, char **argv)
{
    uint32_t addr, count = 4;
    ip4_addr_t ip;
    struct sockaddr_in to;
    uint8_t pkt[sizeof(struct icmp_echo_hdr) + 32], reply[128];
    const char *host = argv[argc - 1];
    if (argc == 4 && !strcmp(argv[1], "-c")) { if (!parse_u32(argv[2], &count)) return USAGE; }
    else if (argc != 2) return USAGE;
    if (!net_resolve(host, &addr)) { tprintf(t, "ping: %s: Name or service not known\n", host); return -1; }
    ip.addr = addr;

    int s = net_socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s < 0) { tputs(t, "ping: cannot open a socket\n"); return -1; }
    struct timeval tv = { 1, 0 };
    lwip_setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = addr;

    tprintf(t, "PING %s (%s): 32 data bytes\n", host, ip4addr_ntoa(&ip));
    uint32_t received = 0, sent = 0;
    uint16_t id = (uint16_t)net_rand();
    for (uint32_t seq = 0; seq < count; seq++) {
        if (t->term->avail(t->term)) { tty_getc(t->term); break; }
        struct icmp_echo_hdr *e = (struct icmp_echo_hdr *)pkt;
        ICMPH_TYPE_SET(e, ICMP_ECHO);
        ICMPH_CODE_SET(e, 0);
        e->chksum = 0;
        e->id = id;
        e->seqno = lwip_htons((uint16_t)seq);
        for (unsigned i = 0; i < 32; i++) pkt[sizeof(*e) + i] = (uint8_t)i;
        e->chksum = inet_chksum(e, sizeof(pkt));
        uint64_t t0 = platform_time_us();
        net_sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to));
        sent++;
        bool got = false;
        for (;;) {
            int n = net_recv(s, reply, sizeof(reply), 0);
            if (n <= 0) break;
            struct ip_hdr *iph = (struct ip_hdr *)reply;
            int hl = IPH_HL(iph) * 4;
            struct icmp_echo_hdr *r = (struct icmp_echo_hdr *)(reply + hl);
            if (n < hl + (int)sizeof(*r) || ICMPH_TYPE(r) != ICMP_ER || r->id != id || r->seqno != e->seqno) continue;
            uint32_t us = (uint32_t)(platform_time_us() - t0);
            tprintf(t, "%d bytes from %s: icmp_seq=%u ttl=%u time=%u.%u ms\n", n - hl, ip4addr_ntoa(&ip),
                    (unsigned)seq, (unsigned)IPH_TTL(iph), (unsigned)(us / 1000), (unsigned)(us % 1000 / 100));
            got = true;
            break;
        }
        if (got) received++;
        else tprintf(t, "Request timeout for icmp_seq %u\n", (unsigned)seq);
        if (seq + 1 < count) task_sleep(1000);
    }
    net_close(s);
    tprintf(t, "--- %s ping statistics ---\n%u packets transmitted, %u packets received, %u%% packet loss\n", host,
            (unsigned)sent, (unsigned)received, sent ? (unsigned)((sent - received) * 100 / sent) : 0);
    return received ? 0 : 1;
}

const struct cmd net_cmds[] = {
    { "ifconfig", "",                     "network interfaces", cmd_ifconfig, 0 },
    { "ping",     "[-c count] <host>",    "send ICMP echo requests", cmd_ping, 0 },
    { "nslookup", "<name>",               "resolve a host name", cmd_nslookup, 0 },
    { NULL, NULL, NULL, NULL, 0 }
};
