/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. The guest side of
 * tools/net-race-test.py: how a connection ends when the program that wrote to it goes away.
 *   netrace send <ip> <port> <bytes>    connects, writes a pattern and exits at once, without closing
 *   netrace close <ip> <port> <bytes>   the same, but closes the socket and then stays for 8 s
 *   netrace spin <seconds>              keeps a processor busy, so that the idle task never runs */
#include "c3os.h"
#include "netapi.h"

static int usage(void)
{
    printf("usage: netrace send|close <ip> <port> <bytes> | netrace spin <seconds>\n");
    return 2;
}

int main(int argc, char **argv)
{
    static uint8_t buf[1024];
    if (argc == 3 && !strcmp(argv[1], "spin")) {
        uint32_t end = millis() + (uint32_t)atoi(argv[2]) * 1000u;
        while ((int32_t)(end - millis()) > 0) { }
        return 0;
    }
    if (argc != 5 || (strcmp(argv[1], "send") && strcmp(argv[1], "close"))) return usage();
    uint32_t ip;
    long total = atoi(argv[4]), sent = 0;
    int s = c3_socket(C3_SOCK_STREAM);
    if (s < 0 || c3_resolve(argv[2], &ip) || c3_connect(s, ip, (uint16_t)atoi(argv[3]))) {
        printf("netrace: no connection\n");
        return 1;
    }
    while (sent < total) {
        long n = total - sent < (long)sizeof(buf) ? total - sent : (long)sizeof(buf);
        for (long i = 0; i < n; i++) buf[i] = (uint8_t)((sent + i) % 251);     /* the host checks every byte */
        int r = c3_send(s, buf, (size_t)n);
        if (r <= 0) { printf("netrace: send failed (%d)\n", r); return 1; }
        sent += r;
    }
    printf("netrace: sent %d\n", (int)sent);
    if (!strcmp(argv[1], "close")) {
        c3_sock_close(s);
        sleep_ms(8000);
    }
    return 0;
}
