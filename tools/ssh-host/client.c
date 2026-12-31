/* Host test client: the SSH library (lib/ssh/) as a program on the development computer, so that its
 * client role can be tested against a stock OpenSSH server without the OS. Not part of the OS image.
 *
 *   client [-p port] [-i keyfile] [-k known_hosts] [-a] [-P password] [-R rekey-bytes] [-t cols,rows] [-v]
 *          user@127.0.0.1 command
 *
 * Standard input goes to the command, its output comes back, the exit status is the command's.
 * 255 connection failure, 254 login refused, 253 request refused, 3 host key not accepted.
 *   client -G keyfile          write a new private key file and keyfile.pub
 *   client -F keyfile          print the fingerprint of the key in a private key file */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include "kernel.h"
#include "ssh.h"

static struct ssh_transport t;
static struct ssh_conn conn;
static const char *known_hosts, *host;
static uint16_t port = 22;
static bool accept_new, host_key_refused;

static int read_file(const char *path, char *buf, int max)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int n = (int)fread(buf, 1, (size_t)max - 1, f);
    fclose(f);
    buf[n] = 0;
    return n;
}

static int host_key_check(void *ctx, const uint8_t pk[32])
{
    static char text[16384];
    char fp[SSH_FP_MAX], line[256];
    int n = known_hosts ? read_file(known_hosts, text, sizeof(text)) : 0;
    (void)ctx;
    ssh_key_fingerprint(pk, fp);
    int state = ssh_known_hosts_check(text, n < 0 ? 0 : n, host, port, pk);
    if (state == SSH_HOST_MATCH) return 0;
    if (state == SSH_HOST_NEW && accept_new && ssh_known_hosts_line(host, port, pk, line, sizeof(line)) > 0) {
        FILE *f = fopen(known_hosts, "ab");
        if (f) { fputs(line, f); fclose(f); fprintf(stderr, "host key added %s\n", fp); return 0; }
    }
    fprintf(stderr, state == SSH_HOST_CHANGED ? "HOST KEY CHANGED %s\n" : "host key unknown %s\n", fp);
    host_key_refused = true;
    return 1;
}

static void on_data(struct ssh_conn *c, int ch, const uint8_t *p, int n, bool err)
{
    for (int done = 0; done < n; ) {
        ssize_t w = write(err ? 2 : 1, p + done, (size_t)(n - done));
        if (w <= 0) exit(250);
        done += (int)w;
    }
    ssh_chan_consumed(c, ch, (uint32_t)n);
}
static const struct ssh_conn_ops ops = { .data = on_data };

static int key_tool(int mode, const char *path)
{
    static char text[SSH_PRIVKEY_MAX];
    uint8_t seed[32], check[4], sk[64], pk[32];
    char pub[128], fp[SSH_FP_MAX], name[512];
    if (mode == 'G') {
        ssh_port_random(seed, 32);
        ssh_port_random(check, 4);
        int n = ssh_privkey_format(seed, check, "host-test", text, sizeof(text));
        FILE *f = n > 0 ? fopen(path, "wb") : NULL;
        if (!f) return 1;
        fwrite(text, 1, (size_t)n, f);
        fclose(f);
    }
    int n = read_file(path, text, sizeof(text));
    int rc = n < 0 ? SSH_KEY_BAD : ssh_privkey_parse(text, n, sk, pk);
    if (rc) { fprintf(stderr, "key file: %s\n", rc == SSH_KEY_ENCRYPTED ? "encrypted" : rc == SSH_KEY_TYPE ? "not ed25519" : "bad"); return 1; }
    ssh_key_fingerprint(pk, fp);
    ssh_key_format_line(pk, pub, sizeof(pub));
    if (mode == 'G') {
        snprintf(name, sizeof(name), "%s.pub", path);
        FILE *f = fopen(name, "wb");
        if (!f) return 1;
        fprintf(f, "%s host-test\n", pub);
        fclose(f);
    }
    printf("%s\n%s\n", fp, pub);
    return 0;
}

int main(int argc, char **argv)
{
    static char keytext[SSH_PRIVKEY_MAX], methods[128], user[64];
    const char *keyfile = NULL, *password = NULL;
    uint8_t sk[64], pk[32], buf[SSH_CHAN_WRITE];
    int o, cols = 0, rows = 0, logged_in = 0;
    bool verbose = false, in_eof = false;

    while ((o = getopt(argc, argv, "p:i:k:aP:R:t:vG:F:")) != -1) {
        if (o == 'p') port = (uint16_t)atoi(optarg);
        else if (o == 'i') keyfile = optarg;
        else if (o == 'k') known_hosts = optarg;
        else if (o == 'a') accept_new = true;
        else if (o == 'P') password = optarg;
        else if (o == 'R') t.rekey_bytes = (uint32_t)atoi(optarg);
        else if (o == 't') sscanf(optarg, "%d,%d", &cols, &rows);
        else if (o == 'v') verbose = true;
        else if (o == 'G' || o == 'F') return key_tool(o, optarg);
    }
    if (argc - optind != 2 || !strchr(argv[optind], '@')) { fprintf(stderr, "usage: see client.c\n"); return 2; }
    host = strchr(argv[optind], '@') + 1;
    snprintf(user, sizeof(user), "%.*s", (int)(host - 1 - argv[optind]), argv[optind]);
    const char *command = argv[optind + 1];

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port) };
    inet_pton(AF_INET, host, &sa.sin_addr);
    struct timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa))) { perror("connect"); return 255; }

    t.fd = fd;
    t.role = SSH_CLIENT;
    t.version = "SSH-2.0-MeoOS_hosttest";
    t.host_key_check = host_key_check;
    t.allow_rekey = true;
    if (!ssh_handshake(&t)) { fprintf(stderr, "key exchange failed\n"); return host_key_refused ? 3 : 255; }
    if (!ssh_auth_start(&t) || ssh_auth_none(&t, user, methods, sizeof(methods)) < 0) return 255;
    if (verbose) fprintf(stderr, "methods %s\n", methods);
    if (keyfile) {
        int n = read_file(keyfile, keytext, sizeof(keytext));
        if (n < 0 || ssh_privkey_parse(keytext, n, sk, pk)) { fprintf(stderr, "cannot use %s\n", keyfile); return 2; }
        logged_in = ssh_auth_pubkey(&t, user, sk, pk);
        if (verbose) fprintf(stderr, "publickey %d\n", logged_in);
    }
    if (logged_in == 0 && password) {
        logged_in = ssh_auth_password(&t, user, password);
        if (verbose) fprintf(stderr, "password %d\n", logged_in);
    }
    if (logged_in != 1) return logged_in < 0 ? 255 : 254;

    ssh_conn_init(&conn, &t, &ops, NULL, 65536);
    int ch = ssh_chan_open(&conn);
    while (ch >= 0 && conn.ch[ch].state == SSH_CH_OPENING)
        if (ssh_conn_poll(&conn, true) < 0) return 255;
    if (ch < 0 || conn.ch[ch].state != SSH_CH_OPEN) return 253;
    uint8_t m[512];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    if (cols) {
        ssh_put_cstring(&b, "xterm");
        ssh_put_u32(&b, (uint32_t)cols); ssh_put_u32(&b, (uint32_t)rows);
        ssh_put_u32(&b, 0); ssh_put_u32(&b, 0);
        ssh_put_string(&b, "\0", 1);                /* terminal modes: only TTY_OP_END */
        if (!ssh_chan_request(&conn, ch, "pty-req", true, m, b.len) || ssh_chan_wait_reply(&conn, ch) < 0) return 253;
        b.len = 0;
    }
    ssh_put_cstring(&b, command);
    bool subsystem = !strncmp(command, "subsystem:", 10);
    if (subsystem) { b.len = 0; ssh_put_cstring(&b, command + 10); }
    if (!ssh_chan_request(&conn, ch, subsystem ? "subsystem" : "exec", true, m, b.len) ||
        ssh_chan_wait_reply(&conn, ch) < 0) return 253;

    while (conn.ch[ch].state == SSH_CH_OPEN) {
        int r = ssh_conn_poll(&conn, false);
        if (r < 0) break;
        bool busy = r > 0;
        struct ssh_chan *k = &conn.ch[ch];
        struct pollfd p = { 0, POLLIN, 0 };
        uint32_t room = k->remote_window < k->remote_max ? k->remote_window : k->remote_max;
        if (room > sizeof(buf)) room = sizeof(buf);
        if (!in_eof && k->state == SSH_CH_OPEN && room && ssh_can_send(&t) && poll(&p, 1, 0) > 0) {
            ssize_t n = read(0, buf, room);
            if (n > 0) { if (ssh_chan_write(&conn, ch, buf, (int)n, false) != n) break; }
            else { in_eof = true; ssh_chan_eof(&conn, ch); }
            busy = true;
        }
        if (!ssh_conn_alive(&conn, 60000, 3)) break;
        if (!busy) usleep(1000);
    }
    if (verbose) fprintf(stderr, "rekeys %u\n", (unsigned)t.rekeys);
    int code = conn.ch[ch].has_exit ? (int)conn.ch[ch].exit_status : 255;
    ssh_wipe(&t);
    close(fd);
    return code;
}
