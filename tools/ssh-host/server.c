/* Host test server: a listener built on the SSH library (lib/ssh/) alone, the way a program other than
 * sshd would use it: keys from its own list, requests as callbacks, several channels, no shell, no pty.
 * It lets the library's server role be tested against the stock OpenSSH client without the OS.
 * Not part of the OS image.
 *
 *   server -p port -a authorized_keys -o known_hosts_line_file [-P password] [-r] [-d fail-delay-ms]
 *
 * One connection at a time. Requests: exec "cat" (echo), "gen N" (N bytes of a pattern), "sink" (count
 * the input and print the count), "exit N"; subsystem "meo-dev" (echo). Everything else is refused. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "kernel.h"
#include "ssh.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

#define WINDOW 32768
enum { IDLE = 0, CAT, GEN, SINK, EXIT, DONE };

static struct chan_state {
    int mode;
    uint8_t buf[WINDOW];
    int have, off;
    unsigned long left, sunk;
    bool in_eof;
    uint32_t status;
} st[SSH_CHANNELS];

static char authorized[8192];
static int authorized_len;
static const char *password;
static struct ssh_lockout lockout;
static uint32_t peer_addr;

static uint32_t now_s(void) { return (uint32_t)time(NULL); }

static bool key_allowed(void *ctx, const char *user, const uint8_t key[32])
{
    (void)ctx; (void)user;
    return ssh_key_in_text(authorized, authorized_len, key);
}
static bool password_ok(void *ctx, const char *user, const char *pw)
{
    (void)ctx; (void)user;
    return !strcmp(pw, password);
}
static bool auth_result(void *ctx, const char *user, const char *method, bool ok)
{
    (void)ctx;
    fprintf(stderr, "[server] %s %s for %s\n", ok ? "accepted" : "failed", method, user);
    if (ok) { ssh_lockout_clear(&lockout, peer_addr, now_s()); return false; }
    return ssh_lockout_fail(&lockout, peer_addr, now_s()) != 0;
}

static bool on_open(struct ssh_conn *c, int ch)
{
    (void)c;
    memset(&st[ch], 0, sizeof(st[ch]));
    return true;
}
static bool on_request(struct ssh_conn *c, int ch, const char *type, struct ssh_reader *args)
{
    char cmd[64];
    int n;
    (void)c;
    const uint8_t *s = ssh_get_string(args, &n);
    if (args->bad || n >= (int)sizeof(cmd) || st[ch].mode != IDLE) return false;
    memcpy(cmd, s, (size_t)n);
    cmd[n] = 0;
    if (!strcmp(type, "subsystem")) {
        if (strcmp(cmd, "meo-dev")) return false;
        st[ch].mode = CAT;
    } else if (!strcmp(type, "exec")) {
        if (!strcmp(cmd, "cat")) st[ch].mode = CAT;
        else if (!strcmp(cmd, "sink")) st[ch].mode = SINK;
        else if (!strncmp(cmd, "gen ", 4)) { st[ch].mode = GEN; st[ch].left = strtoul(cmd + 4, NULL, 10); }
        else if (!strncmp(cmd, "exit ", 5)) { st[ch].mode = EXIT; st[ch].status = (uint32_t)atoi(cmd + 5); }
        else return false;
    } else return false;                        /* shell, pty-req, env, ...: not offered */
    return true;
}
static void on_data(struct ssh_conn *c, int ch, const uint8_t *p, int n, bool err)
{
    struct chan_state *s = &st[ch];
    (void)err;
    if (s->mode != CAT) { s->sunk += (unsigned long)n; ssh_chan_consumed(c, ch, (uint32_t)n); return; }
    if (s->have + n > WINDOW) {                 /* make room: what is before 'off' has been sent */
        memmove(s->buf, s->buf + s->off, (size_t)(s->have - s->off));
        s->have -= s->off;
        s->off = 0;
    }
    if (s->have + n > WINDOW) abort();          /* the library's window accounting failed */
    memcpy(s->buf + s->have, p, (size_t)n);
    s->have += n;
}
static void on_eof(struct ssh_conn *c, int ch) { (void)c; st[ch].in_eof = true; }
static void on_closed(struct ssh_conn *c, int ch) { (void)c; st[ch].mode = IDLE; }

static const struct ssh_conn_ops conn_ops = { on_open, on_request, on_data, on_eof, on_closed };

static void finish(struct ssh_conn *c, int ch, uint32_t status)
{
    ssh_chan_exit_status(c, ch, status);
    ssh_chan_eof(c, ch);
    ssh_chan_close(c, ch);
    if (st[ch].mode != IDLE) st[ch].mode = DONE;
}

/* Move every channel's program forward. True when something was done. */
static bool work(struct ssh_conn *c)
{
    bool busy = false;
    for (int ch = 0; ch < SSH_CHANNELS; ch++) {
        struct chan_state *s = &st[ch];
        if (c->ch[ch].state != SSH_CH_OPEN) continue;
        if (s->mode == CAT) {
            if (s->have > s->off) {
                int w = ssh_chan_write(c, ch, s->buf + s->off, s->have - s->off, false);
                if (w > 0) { s->off += w; ssh_chan_consumed(c, ch, (uint32_t)w); busy = true; }
                if (s->off == s->have) s->off = s->have = 0;
            } else if (s->in_eof) finish(c, ch, 0);
        } else if (s->mode == GEN) {
            uint8_t chunk[SSH_CHAN_WRITE];
            if (!s->left) { finish(c, ch, 0); continue; }
            int n = s->left < sizeof(chunk) ? (int)s->left : (int)sizeof(chunk);
            for (int i = 0; i < n; i++) chunk[i] = (uint8_t)((s->left - (unsigned long)i) * 31 + ch);
            int w = ssh_chan_write(c, ch, chunk, n, false);
            if (w > 0) { s->left -= (unsigned long)w; busy = true; }
        } else if (s->mode == SINK && s->in_eof) {
            char text[32];
            int n = snprintf(text, sizeof(text), "%lu\n", s->sunk);
            if (ssh_chan_write(c, ch, text, n, false) == n) finish(c, ch, 0);
        } else if (s->mode == EXIT) {
            ssh_chan_write(c, ch, "bye\n", 4, true);
            finish(c, ch, s->status);
        }
    }
    return busy;
}

int main(int argc, char **argv)
{
    static struct ssh_transport t;
    static struct ssh_conn conn;
    uint8_t seed[32], host_sk[64], host_pk[32];
    char line[256], user[SSH_USER_MAX];
    const char *keys = NULL, *out = NULL;
    uint16_t port = 0;
    bool rekey = false;
    int o, one = 1;
    struct ssh_auth_cfg cfg = { 3, 40, 2000, 300 };

    while ((o = getopt(argc, argv, "p:a:o:P:rd:")) != -1) {
        if (o == 'p') port = (uint16_t)atoi(optarg);
        else if (o == 'a') keys = optarg;
        else if (o == 'o') out = optarg;
        else if (o == 'P') password = optarg;
        else if (o == 'r') rekey = true;
        else if (o == 'd') cfg.delay_password_ms = cfg.delay_pubkey_ms = (uint32_t)atoi(optarg);
    }
    if (!port || !keys || !out) { fprintf(stderr, "usage: see server.c\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    FILE *f = fopen(keys, "rb");
    if (f) { authorized_len = (int)fread(authorized, 1, sizeof(authorized), f); fclose(f); }

    ssh_port_random(seed, 32);
    crypto_ed25519_key_pair(host_sk, host_pk, seed);
    ssh_known_hosts_line("127.0.0.1", port, host_pk, line, sizeof(line));
    f = fopen(out, "wb");
    if (!f) return 2;
    fputs(line, f);
    fclose(f);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) || listen(ls, 8)) { perror("listen"); return 2; }
    fprintf(stderr, "[server] listening on 127.0.0.1:%d\n", port);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int fd = accept(ls, (struct sockaddr *)&peer, &pl);
        if (fd < 0) continue;
        peer_addr = peer.sin_addr.s_addr;
        uint32_t locked = ssh_lockout_remaining(&lockout, peer_addr, now_s(), NULL);
        if (locked) { fprintf(stderr, "[server] refusing: locked out for %u s\n", (unsigned)locked); close(fd); continue; }
        struct timeval tv = { 30, 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        memset(&t, 0, sizeof(t));
        memset(st, 0, sizeof(st));
        t.fd = fd;
        t.role = SSH_SERVER;
        t.version = "SSH-2.0-MeoOS_hosttest";
        t.host_sk = host_sk;
        memcpy(t.host_pk, host_pk, 32);
        t.allow_rekey = rekey;
        t.timed = true;                         /* login time limit */
        t.deadline = ssh_port_ms() + 30000;
        struct ssh_auth_ops auth = { key_allowed, password ? password_ok : NULL, auth_result };
        if (ssh_handshake(&t) && ssh_auth_serve(&t, &auth, NULL, &cfg, user)) {
            t.timed = false;
            ssh_conn_init(&conn, &t, &conn_ops, NULL, WINDOW);
            for (;;) {
                int r = ssh_conn_poll(&conn, false);
                if (r < 0) break;
                if (!work(&conn) && !r) usleep(1000);
            }
            fprintf(stderr, "[server] connection of %s ended, rekeys %u\n", user, (unsigned)t.rekeys);
        } else fprintf(stderr, "[server] connection ended before login\n");
        ssh_wipe(&t);
        close(fd);
    }
}
