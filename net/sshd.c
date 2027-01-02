/* SSH-2 server (RFC 4253/4252/4254) on the SSH library (lib/ssh/, include/ssh.h).
 *   transport     the library's: curve25519-sha256 with strict KEX, ssh-ed25519 host key,
 *                 chacha20-poly1305@openssh.com. Re-keying is left off here (the library can do it; it has not
 *                 been tested on the OS yet), so a peer's second KEXINIT ends the connection
 *   auth          publickey (ssh-ed25519, ~/.ssh/authorized_keys) and password (/etc/shadow);
 *                 policy, configuration and the lockout table are in sshd_auth.c (docs/network/ssh.md)
 *   channels      one "session" channel per connection: shell or exec, with or without a pty. Exec without a
 *                 pty is binary-safe in both directions (docs/network/ssh.md): its input is a stream that only the
 *                 client's EOF ends, as a pipe does, and no byte of it is a key. scp (net/scp.c) relies on it
 * The login loop and the channel code below are still this file's own; the library has both in a more general
 * form (ssh_auth_serve, ssh_conn_*), see docs/network/ssh-client-design.md section 3.
 * Not implemented: port forwarding, sftp. */
#include "net.h"
#include "proc.h"
#include "firewall.h"
#include "fw_core.h"
#include "scp.h"
#include "shell.h"
#include "service.h"
#include "users.h"
#include "sshd_auth.h"
#include "ssh.h"
#include "vfs.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "lwip/sockets.h"
#include "netsock.h"
#include "lwip/errno.h"
#include "lwip/netif.h"
#include "netdev.h"

#define MAX_SESSIONS    2
#define VERSION         "SSH-2.0-MeoOS_" C3OS_VERSION
/* A session's rings, taken from the heap for as long as it lasts. The channel window bounds an upload the way
 * the TCP window does: one of them per round trip. Both sizes are powers of two. */
#define RX_RING         (256 * 1024)    /* also the channel window we advertise */
#define TX_RING         (64 * 1024)
#define RX_PACKET       (SSH_IN_MAX - 96)       /* most data the client puts in one packet */
#define LOOP_BUSY_MS    100         /* after data moved, look again every ms for this long */
#define LOOP_IDLE_MS    5
#define HOSTKEY_PATH    "/etc/ssh/ssh_host_ed25519_key"
#define SEND_TIMEOUT_S  30          /* after login: a peer that stops reading must not hold a session forever */
#define HANGUP_KEYS_MS  5000        /* a terminal command has this long to act on Ctrl-C after its connection dropped */
#define HANGUP_PIPE_MS  500         /* one without a terminal has this long to finish with what it has received */

struct ssh {
    struct ssh_transport t;         /* socket, keys, packet buffers; t.closed: connection is gone or being torn down */
    char peer[20];
    uint32_t peer_addr;             /* IPv4, network order: key of the lockout table */
    bool authed;                    /* logged in; until then the connection must finish by grace_deadline */
    uint32_t grace_deadline;        /* tick at which a connection that has not logged in is dropped */

    /* channel */
    bool chan_open, shell_started, shell_done, pty, close_sent;
    bool eof;                       /* the client will send no more channel data */
    int exit_status;                /* of the exec command, reported when the channel closes */
    uint32_t remote_chan, remote_window, remote_max_packet;
    uint32_t consumed;              /* bytes the shell read since the last window adjust */
    uint8_t *rx, *tx;               /* RX_RING and TX_RING bytes; gone once the session is over */
    volatile uint32_t rx_head, rx_tail;
    sem_t rx_sem;
    volatile uint32_t tx_head, tx_tail;
    struct tty tty;
    struct user user;
    char exec[CMDLINE_MAX];         /* as long as a line typed at the shell */
    int shell_pid;
    uint32_t shell_serial;          /* tells that task from a later one in the same slot */
};

static uint8_t host_sk[64], host_pk[32];
static int sessions;
static int unauthed;            /* sessions that have not logged in yet (MaxStartups) */

/* ---- authentication (RFC 4252); the decisions are made in sshd_auth.c ---- */
#define AUTH_MAX_REQUESTS   40      /* per connection, whatever they are: bounds key queries and "none" */
#define FAIL_DELAY_PASSWORD 2000    /* ms from a request to its failure reply */
#define FAIL_DELAY_PUBKEY   300
/* The signature covers string session_id followed by the request up to the signature (RFC 4252
 * section 7), which is exactly the first 'signed_len' bytes of the payload. */
static bool pubkey_signature_ok(struct ssh *s, int signed_len, const uint8_t key[32], const uint8_t sig[64])
{
    uint8_t *msg = kmalloc((size_t)(4 + 32 + signed_len));
    if (!msg) return false;
    struct ssh_buf b = { msg, 0, 4 + 32 + signed_len, false };
    ssh_put_string(&b, s->t.session_id, 32);
    ssh_put(&b, s->t.payload, signed_len);
    bool ok = !b.overflow && crypto_ed25519_check(sig, key, msg, (size_t)b.len) == 0;
    kfree(msg);
    return ok;
}

/* User names come from the network: keep only what an account name can contain, so that the
 * name is safe to look up and to print. Anything else becomes "*", which is never an account. */
static void clean_user_name(char *out, const uint8_t *user, int len)
{
    bool ok = len > 0 && len < USER_NAME_MAX;
    for (int i = 0; ok && i < len; i++) {
        uint8_t c = user[i];
        ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    }
    if (ok) { memcpy(out, user, (size_t)len); out[len] = 0; }
    else strcpy(out, "*");
}

static void sleep_until(uint32_t when)
{
    int32_t left = (int32_t)(when - ticks);
    if (left > 0) task_sleep((uint32_t)left);
}

static bool authenticate(struct ssh *s)
{
    uint8_t m[96];
    struct ssh_buf b;
    int n, failures = 0;

    if (ssh_recv(&s->t, true) <= 0 || s->t.payload[0] != SSH_MSG_SERVICE_REQUEST) return false;
    struct ssh_reader r = { s->t.payload + 1, s->t.payload_len - 1, false };
    const uint8_t *svc = ssh_get_string(&r, &n);
    if (r.bad || !ssh_string_is(svc, n, "ssh-userauth")) return false;
    b = (struct ssh_buf){ m, 0, sizeof(m), false };
    ssh_put_u8(&b, SSH_MSG_SERVICE_ACCEPT);
    ssh_put_cstring(&b, "ssh-userauth");
    if (!ssh_send(&s->t, m, b.len)) return false;

    for (int requests = 0; ; ) {
        char name[USER_NAME_MAX], pw[USER_PASSWORD_MAX + 1];
        if ((int32_t)(ticks - s->grace_deadline) > 0) return false;
        int rc = ssh_recv(&s->t, true);
        if (rc <= 0) return false;
        if (s->t.payload[0] == SSH_MSG_IGNORE || s->t.payload[0] == SSH_MSG_DEBUG) continue;
        if (s->t.payload[0] != SSH_MSG_USERAUTH_REQUEST) return false;
        if (++requests > AUTH_MAX_REQUESTS) { ssh_disconnect(&s->t, 2, "Too many authentication requests"); return false; }
        uint32_t arrived = ticks, delay = 0;
        r = (struct ssh_reader){ s->t.payload + 1, s->t.payload_len - 1, false };
        int ulen, slen, mlen, plen = 0;
        const uint8_t *user = ssh_get_string(&r, &ulen);
        const uint8_t *service = ssh_get_string(&r, &slen);
        const uint8_t *method = ssh_get_string(&r, &mlen);
        if (r.bad) return false;
        if (!ssh_string_is(service, slen, "ssh-connection")) { ssh_disconnect(&s->t, 7, "only ssh-connection is available"); return false; }
        clean_user_name(name, user, ulen);

        /* Every path below takes the same steps for an unknown user as for a known one, and a
         * failure is answered a fixed time after the request arrived, never sooner. */
        const char *how = NULL;         /* method of a request that counts as an attempt */
        bool ok = false;
        if (ssh_string_is(method, mlen, "password")) {
            bool change = ssh_get_u8(&r);
            const uint8_t *p = ssh_get_string(&r, &plen);
            if (r.bad) return false;
            how = "password";
            delay = FAIL_DELAY_PASSWORD;
            /* with password logins switched off nobody is checked, so everybody gets the same answer */
            if (sshd_cfg.password_auth && !change && plen < (int)sizeof(pw) && !memchr(p, 0, (size_t)plen)) {
                memcpy(pw, p, (size_t)plen); pw[plen] = 0;
                ok = sshd_auth_password(name, pw, &s->user);
                crypto_wipe(pw, sizeof(pw));
            }
        } else if (ssh_string_is(method, mlen, "publickey")) {
            int alen, blen, siglen;
            struct user u;
            bool has_sig = ssh_get_u8(&r);
            const uint8_t *alg = ssh_get_string(&r, &alen);
            const uint8_t *blob = ssh_get_string(&r, &blen);
            int signed_len = (int)(r.p - s->t.payload);
            if (r.bad) return false;
            const uint8_t *key = ssh_key_from_blob(blob, blen, 32);
            bool usable = key && blen == SSH_KEY_BLOB_LEN && ssh_string_is(alg, alen, "ssh-ed25519") &&
                          sshd_auth_pubkey(name, key, &u);
            delay = FAIL_DELAY_PUBKEY;
            if (usable && !has_sig) {
                /* the client asks whether signing with this key would be worth it: it would */
                b = (struct ssh_buf){ m, 0, sizeof(m), false };
                ssh_put_u8(&b, SSH_MSG_USERAUTH_PK_OK);
                ssh_put_string(&b, alg, alen);
                ssh_put_string(&b, blob, blen);
                if (b.overflow || !ssh_send(&s->t, m, b.len)) return false;
                continue;
            }
            /* A refused query is not an attempt (a client with several keys must not lock itself out;
             * AUTH_MAX_REQUESTS bounds the probing) but it is answered as slowly as a failure. */
            if (!has_sig) sleep_until(arrived + delay);
            else how = "publickey";
            if (has_sig) {
                const uint8_t *sigblob = ssh_get_string(&r, &siglen);
                if (r.bad) return false;
                const uint8_t *sig = siglen == SSH_SIG_BLOB_LEN ? ssh_key_from_blob(sigblob, siglen, 64) : NULL;
                ok = usable && sig && pubkey_signature_ok(s, signed_len, key, sig);
                if (ok) s->user = u;
            }
        }
        /* "none" (every client starts with it) and unknown methods get the list and are not counted */

        if (ok) {
            uint8_t success = SSH_MSG_USERAUTH_SUCCESS;
            kprintf("[sshd] %s logged in from %s (%s)\n", s->user.name, s->peer, how);
            sshd_lockout_clear(s->peer_addr);
            lwip_setsockopt(s->t.fd, SOL_SOCKET, SO_SNDTIMEO, &(struct timeval){ SEND_TIMEOUT_S, 0 }, sizeof(struct timeval));
            s->authed = true;
            s->t.timed = false;         /* from now on a wait ends after 30 s without a packet, not at the login deadline */
            irq_state_t f = arch_irq_save();
            unauthed--;
            arch_irq_restore(f);
            return ssh_send(&s->t, &success, 1);
        }
        if (how) {
            failures++;
            kprintf("[sshd] failed %s for %s from %s\n", how, name, s->peer);
            uint32_t locked = sshd_lockout_fail(s->peer_addr);
            sleep_until(arrived + delay);
            if (locked) {
                kprintf("[sshd] %s is locked out for %u s after repeated failures\n", s->peer, (unsigned)locked);
                ssh_disconnect(&s->t, 2, "Too many authentication failures");
                return false;
            }
            if (failures >= sshd_cfg.max_auth_tries) { ssh_disconnect(&s->t, 2, "Too many authentication failures"); return false; }
        }
        b = (struct ssh_buf){ m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_USERAUTH_FAILURE);
        ssh_put_cstring(&b, sshd_cfg.password_auth ? "publickey,password" : "publickey");
        ssh_put_u8(&b, 0);
        if (!ssh_send(&s->t, m, b.len)) return false;
    }
}

/* ---- the session's terminal ----
 * Two rings between the session task and the tasks that use the terminal: rx (what the client typed) and tx
 * (what they print). Several tasks can read and write the terminal at once (a pipeline, a background job), and
 * with several cores at the same moment, so every look at a ring and every change of it, on both sides, happens
 * inside one arch_irq_save section: data and index together. Nothing waits or calls the network inside one. */
static int ssh_tty_avail(struct tty *t)
{
    struct ssh *s = t->priv;
    irq_state_t f = arch_irq_save();
    int n = (int)(s->rx_head - s->rx_tail);
    arch_irq_restore(f);
    return n;
}

static bool ssh_tty_hungup(struct tty *t)
{
    struct ssh *s = t->priv;
    return s->t.closed;
}

static int ssh_tty_getc(struct tty *t)
{
    struct ssh *s = t->priv;
    for (;;) {
        int c = -1;
        irq_state_t f = arch_irq_save();
        if (s->rx_head != s->rx_tail) {
            c = s->rx[s->rx_tail % RX_RING];
            s->rx_tail++;
            s->consumed++;
        }
        arch_irq_restore(f);
        if (c >= 0) return c;
        if (s->t.closed || s->eof) return -1;
        sem_wait_timeout(&s->rx_sem, 200);
    }
}

/* A block of piped input (exec without a pty): waits for at least one byte, 0 at the end of the data */
static int ssh_tty_read(struct tty *t, void *buf, int n)
{
    struct ssh *s = t->priv;
    while (n > 0) {
        irq_state_t f = arch_irq_save();
        uint32_t have = s->rx_head - s->rx_tail, done = (uint32_t)n < have ? (uint32_t)n : have;
        uint32_t at = s->rx_tail % RX_RING, first = done < RX_RING - at ? done : RX_RING - at;
        if (done) {
            memcpy(buf, s->rx + at, first);
            memcpy((uint8_t *)buf + first, s->rx, done - first);
            s->rx_tail += done;
            s->consumed += done;
        }
        arch_irq_restore(f);
        if (done) return (int)done;
        if (s->t.closed || s->eof) break;
        sem_wait_timeout(&s->rx_sem, 200);
    }
    return 0;
}

/* Append to the rx ring what fits; how many bytes were taken */
static int rx_put(struct ssh *s, const uint8_t *data, int n)
{
    irq_state_t f = arch_irq_save();
    uint32_t room = s->rx ? RX_RING - (s->rx_head - s->rx_tail) : 0, done = (uint32_t)n < room ? (uint32_t)n : room;
    uint32_t at = s->rx_head % RX_RING, first = done < RX_RING - at ? done : RX_RING - at;
    if (done) {
        memcpy(s->rx + at, data, first);
        memcpy(s->rx, data + first, done - first);
    }
    s->rx_head += done;
    arch_irq_restore(f);
    return (int)done;
}

/* Append all of it to the tx ring, waiting for room as long as the connection lasts */
static void tx_put(struct ssh *s, const char *p, int n)
{
    while (n > 0 && !s->t.closed) {
        irq_state_t f = arch_irq_save();
        uint32_t room = TX_RING - (s->tx_head - s->tx_tail), done = (uint32_t)n < room ? (uint32_t)n : room;
        uint32_t at = s->tx_head % TX_RING, first = done < TX_RING - at ? done : TX_RING - at;
        if (s->tx) {
            memcpy(s->tx + at, p, first);
            memcpy(s->tx, p + first, done - first);
            s->tx_head += done;
        }
        arch_irq_restore(f);
        p += done;
        n -= (int)done;
        if (!done) task_sleep(1);
    }
}

static bool tx_pending(struct ssh *s)
{
    irq_state_t f = arch_irq_save();
    bool pending = s->tx_head != s->tx_tail;
    arch_irq_restore(f);
    return pending;
}

static void ssh_tty_write(struct tty *t, const char *p, int n)
{
    struct ssh *s = t->priv;
    if (!s->pty) {                      /* file data goes as it is */
        tx_put(s, p, n);
        return;
    }
    while (n > 0) {
        int line = 0;
        while (line < n && p[line] != '\n') line++;
        tx_put(s, p, line);
        if (line < n) { tx_put(s, "\r\n", 2); line++; }
        p += line;
        n -= line;
    }
}

static void shell_task(void *arg)
{
    struct ssh *s = arg;
    current_task->uid = s->user.uid;
    current_task->gid = s->user.gid;
    if (s->exec[0]) {
        if (vfs_chdir(s->user.home)) vfs_chdir("/");
        if (!strncmp(s->exec, "scp ", 4)) {
            s->pty = false;                 /* file data: never translate newlines */
            s->exit_status = scp_exec(&s->tty, s->exec);
        } else {
            shell_exec(&s->tty, s->exec);
            s->exit_status = shell_last_status();
        }
    } else {
        if (s->pty) task_developer_session();   /* somebody at a terminal, not a script fed to a shell */
        shell_run(&s->tty, true);
    }
    s->shell_done = true;
}

/* ---- connection protocol ---- */
static bool chan_reply(struct ssh *s, bool ok)
{
    uint8_t m[8];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    ssh_put_u8(&b, ok ? SSH_MSG_CHANNEL_SUCCESS : SSH_MSG_CHANNEL_FAILURE);
    ssh_put_u32(&b, s->remote_chan);
    return ssh_send(&s->t, m, b.len);
}

static void start_shell(struct ssh *s)
{
    s->tty.getc = ssh_tty_getc;
    s->tty.avail = ssh_tty_avail;
    s->tty.hungup = ssh_tty_hungup;
    s->tty.write = ssh_tty_write;
    s->tty.priv = s;
    s->tty.term = &s->tty;
    s->tty.ansi = s->pty;
    if (s->exec[0] && !s->pty) {
        /* No terminal: the input is data, as from a pipe. Ctrl-C and Ctrl-D are bytes like any other. */
        s->tty.pipe = 1;
        s->tty.read = ssh_tty_read;
    }
    irq_state_t f = arch_irq_save();            /* the serial is read before the new task can run and end */
    s->shell_pid = task_create("sh", shell_task, s, SHELL_STACK, 2, &s->tty);
    s->shell_started = s->shell_pid >= 0;
    if (s->shell_started) s->shell_serial = tasks[s->shell_pid].serial;
    arch_irq_restore(f);
    if (!s->shell_started) s->shell_done = true;
}

static bool handle_message(struct ssh *s)
{
    uint8_t m[64];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    struct ssh_reader r = { s->t.payload + 1, s->t.payload_len - 1, false };
    int n;
    switch (s->t.payload[0]) {
    case SSH_MSG_IGNORE: case SSH_MSG_DEBUG: case SSH_MSG_UNIMPLEMENTED:
        return true;
    case SSH_MSG_DISCONNECT:
        return false;
    case SSH_MSG_KEXINIT:
        ssh_disconnect(&s->t, 2, "re-keying is not supported");
        return false;
    case SSH_MSG_GLOBAL_REQUEST: {
        ssh_get_string(&r, &n);
        if (ssh_get_u8(&r)) { uint8_t fail = SSH_MSG_REQUEST_FAILURE; return ssh_send(&s->t, &fail, 1); }
        return true;
    }
    case SSH_MSG_CHANNEL_OPEN: {
        const uint8_t *type = ssh_get_string(&r, &n);
        uint32_t sender = ssh_get_u32(&r), window = ssh_get_u32(&r), maxp = ssh_get_u32(&r);
        if (r.bad) return false;
        if (!ssh_string_is(type, n, "session") || s->chan_open || maxp < 16) {
            ssh_put_u8(&b, SSH_MSG_CHANNEL_OPEN_FAILURE);
            ssh_put_u32(&b, sender);
            ssh_put_u32(&b, 1);
            ssh_put_cstring(&b, "only one session channel is supported");
            ssh_put_cstring(&b, "");
            return ssh_send(&s->t, m, b.len);
        }
        s->chan_open = true;
        s->remote_chan = sender;
        s->remote_window = window;
        s->remote_max_packet = maxp;
        ssh_put_u8(&b, SSH_MSG_CHANNEL_OPEN_CONFIRMATION);
        ssh_put_u32(&b, sender);
        ssh_put_u32(&b, 0);
        ssh_put_u32(&b, RX_RING);
        ssh_put_u32(&b, RX_PACKET);
        return ssh_send(&s->t, m, b.len);
    }
    case SSH_MSG_CHANNEL_WINDOW_ADJUST:
        ssh_get_u32(&r);
        s->remote_window += ssh_get_u32(&r);
        return !r.bad;
    case SSH_MSG_CHANNEL_DATA: {
        if (!s->chan_open) return false;
        ssh_get_u32(&r);
        const uint8_t *data = ssh_get_string(&r, &n);
        if (r.bad) return false;
        /* The window we advertise never exceeds the free space in the ring, so an honest client
         * cannot overflow it. Dropping the excess silently would corrupt a file transfer. */
        if (rx_put(s, data, n) != n) { ssh_disconnect(&s->t, 2, "channel window exceeded"); return false; }
        sem_post(&s->rx_sem);
        return true;
    }
    case SSH_MSG_CHANNEL_REQUEST: {
        if (!s->chan_open) return false;        /* no shell or exec without a channel */
        ssh_get_u32(&r);
        const uint8_t *type = ssh_get_string(&r, &n);
        bool want_reply = ssh_get_u8(&r);
        bool ok = false;
        if (r.bad) return false;
        if (ssh_string_is(type, n, "pty-req")) {
            int term_len;
            ssh_get_string(&r, &term_len);              /* TERM; then the width in columns */
            uint32_t cols = ssh_get_u32(&r);
            if (!r.bad && cols <= 1000) s->tty.cols = (uint16_t)cols;
            s->pty = true;
            ok = true;
        } else if (ssh_string_is(type, n, "shell") && !s->shell_started) {
            start_shell(s);
            ok = s->shell_started;
        } else if (ssh_string_is(type, n, "exec") && !s->shell_started) {
            int len;
            const uint8_t *cmd = ssh_get_string(&r, &len);
            if (!r.bad && len < (int)sizeof(s->exec) && len > 0) {
                memcpy(s->exec, cmd, (size_t)len);
                s->exec[len] = 0;
                start_shell(s);
                ok = s->shell_started;
            }
        } else if (ssh_string_is(type, n, "window-change")) {
            uint32_t cols = ssh_get_u32(&r);
            if (!r.bad && cols <= 1000) s->tty.cols = (uint16_t)cols;
            return true;
        }
        return want_reply ? chan_reply(s, ok) : true;
    }
    case SSH_MSG_CHANNEL_EOF:
        s->eof = true;                      /* readers get -1 once the ring is empty */
        sem_post(&s->rx_sem);
        return true;
    case SSH_MSG_CHANNEL_CLOSE:
        return false;
    default: {
        ssh_put_u8(&b, SSH_MSG_UNIMPLEMENTED);
        ssh_put_u32(&b, s->t.seq_in - 1);
        return ssh_send(&s->t, m, b.len);
    }
    }
}

/* Move shell output from the ring into one CHANNEL_DATA packet */
static bool flush_output(struct ssh *s)
{
    uint8_t m[9 + SSH_CHAN_WRITE];
    uint32_t limit = SSH_CHAN_WRITE;
    if (limit > s->remote_window) limit = s->remote_window;
    if (limit > s->remote_max_packet) limit = s->remote_max_packet;
    /* take the bytes out of the ring in one step; the packet is built and sent after it */
    irq_state_t f = arch_irq_save();
    uint32_t n = s->tx_head - s->tx_tail;
    if (n > limit) n = limit;
    uint32_t at = s->tx_tail % TX_RING, first = n < TX_RING - at ? n : TX_RING - at;
    memcpy(m + 9, s->tx + at, first);
    memcpy(m + 9 + first, s->tx, n - first);
    s->tx_tail += n;
    arch_irq_restore(f);
    if (!n) return true;
    struct ssh_buf b = { m, 0, 9, false };
    ssh_put_u8(&b, SSH_MSG_CHANNEL_DATA);
    ssh_put_u32(&b, s->remote_chan);
    ssh_put_u32(&b, n);
    s->remote_window -= n;
    return ssh_send(&s->t, m, 9 + (int)n);
}

static void connection_loop(struct ssh *s)
{
    uint8_t m[64];
    uint32_t moved = ticks;             /* when data last went either way */
    for (;;) {
        bool busy = false;
        int r = ssh_recv(&s->t, false);
        if (r < 0) return;
        if (r > 0) { if (!handle_message(s)) return; busy = true; }

        /* during a key exchange channel data waits for the new keys (RFC 4253 7.1) */
        if (s->shell_started && !s->t.kex_sent && s->remote_window && tx_pending(s)) {
            if (!flush_output(s)) return;
            busy = true;
        }
        /* give the client more window once the shell has read what it sent */
        if (s->consumed >= RX_RING / 4) {
            irq_state_t f = arch_irq_save();
            uint32_t add = s->consumed;
            s->consumed = 0;
            arch_irq_restore(f);
            struct ssh_buf b = { m, 0, sizeof(m), false };
            ssh_put_u8(&b, SSH_MSG_CHANNEL_WINDOW_ADJUST);
            ssh_put_u32(&b, s->remote_chan);
            ssh_put_u32(&b, add);
            if (!ssh_send(&s->t, m, b.len)) return;
        }
        if (s->shell_started && s->shell_done && !tx_pending(s)) {
            struct ssh_buf b = { m, 0, sizeof(m), false };
            ssh_put_u8(&b, SSH_MSG_CHANNEL_REQUEST);
            ssh_put_u32(&b, s->remote_chan);
            ssh_put_cstring(&b, "exit-status");
            ssh_put_u8(&b, 0);
            ssh_put_u32(&b, (uint32_t)s->exit_status);
            ssh_send(&s->t, m, b.len);
            b.len = 0; ssh_put_u8(&b, SSH_MSG_CHANNEL_EOF); ssh_put_u32(&b, s->remote_chan);
            ssh_send(&s->t, m, b.len);
            b.len = 0; ssh_put_u8(&b, SSH_MSG_CHANNEL_CLOSE); ssh_put_u32(&b, s->remote_chan);
            ssh_send(&s->t, m, b.len);
            /* Let the client close its side first. Closing the socket while its last packets are
             * still unread makes lwIP reset the connection, which can cost the client the tail of
             * the output it has not read yet. */
            for (uint32_t until = ticks + 3000; (int32_t)(ticks - until) < 0; ) {
                r = ssh_recv(&s->t, false);
                if (r < 0) break;
                if (!r) task_sleep(5);
            }
            return;
        }
        if (busy) moved = ticks;
        else task_sleep(ticks - moved < LOOP_BUSY_MS ? 1 : LOOP_IDLE_MS);
    }
}

/* ---- sessions whose terminal is still in use ----
 * A background job ("command &") is not a child of the session's shell: it goes on after the session and keeps
 * the session's struct tty, which is part of struct ssh. Freeing that memory under it would let the job read and
 * write through a dead pointer, into whatever the next session puts there. Ending the job is no answer either: a
 * task stopped at an arbitrary point can sit in the middle of a file system call. So the memory of such a session
 * is kept ("retired") until no task has its terminal any more. With 'closed' set the terminal gives -1 on every
 * read and drops every write, so the job simply runs without one. */
#define RETIRED_MAX 12          /* every entry needs a task of its own to stay: the task table is the real limit */
static struct ssh *retired[RETIRED_MAX];

/* task_alive(), not the task's state: a task that was ended from another core is a zombie at once but may still
 * be running there, inside this terminal's write, until that core lets go of it. task_alive() stays true for
 * that long (with one core the two are the same). Freeing the session on "zombie" alone would pull the memory
 * out from under it. */
static bool terminal_in_use(const struct tty *t)
{
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].tty == t && &tasks[i] != current_task && task_alive(i, tasks[i].serial))
            return true;
    return false;
}

/* Give back the rings of a session that is over: a job that keeps its terminal reads end of input and what it
 * writes is dropped, so it needs none */
static void drop_rings(struct ssh *s)
{
    irq_state_t f = arch_irq_save();
    uint8_t *rx = s->rx, *tx = s->tx;
    s->rx = s->tx = NULL;
    s->rx_tail = s->rx_head;
    s->tx_tail = s->tx_head;
    arch_irq_restore(f);
    kfree(rx);
    kfree(tx);
}

/* Free the retired sessions that nobody uses any more */
static void reap_retired(void)
{
    for (int i = 0; i < RETIRED_MAX; i++) {
        irq_state_t f = arch_irq_save();
        struct ssh *s = retired[i];
        if (s && terminal_in_use(&s->tty)) s = NULL;
        if (s) retired[i] = NULL;
        arch_irq_restore(f);
        kfree(s);
    }
}

static bool has_retired(void)
{
    for (int i = 0; i < RETIRED_MAX; i++) if (retired[i]) return true;
    return false;
}

/* Free a finished session, now or once its terminal is unused. The keys are gone already. */
static void release_session(struct ssh *s)
{
    drop_rings(s);
    for (;;) {
        reap_retired();
        irq_state_t f = arch_irq_save();
        bool used = terminal_in_use(&s->tty), kept = false;
        for (int i = 0; used && !kept && i < RETIRED_MAX; i++)
            if (!retired[i]) { retired[i] = s; kept = true; }
        arch_irq_restore(f);
        if (!used) { kfree(s); return; }
        if (kept) return;
        task_sleep(1000);       /* no room to keep it: hold on to it (and to the session slot) until there is */
    }
}

static void session_task(void *arg)
{
    struct ssh *s = arg;
    if (ssh_handshake(&s->t) && authenticate(s)) connection_loop(s);
    if (!s->authed) {
        irq_state_t f = arch_irq_save();
        unauthed--;
        arch_irq_restore(f);
        if ((int32_t)(ticks - s->grace_deadline) > 0)
            kprintf("[sshd] %s did not log in within %u s, closing\n", s->peer, (unsigned)sshd_cfg.login_grace);
    }
    s->t.closed = true;
    /* give the socket back first: a command that keeps running must not keep the peer's connection open */
    net_close(s->t.fd);
    sem_post(&s->rx_sem);
    /* The shell notices the closed terminal on its next read. A command that does not read (sleep, a loop) would
     * otherwise keep this session, its heap and one of the few session slots forever: push Ctrl-C and Ctrl-D, and
     * after 5 s end the shell task. Without a terminal there is no key that interrupts, and pushed bytes would end
     * up in the command's data: push nothing and end the shell task soon. */
    bool keys = !s->tty.pipe;
    for (int waited = 0; s->shell_started && !s->shell_done; waited += 20) {
        if (waited == 0 && keys) rx_put(s, (const uint8_t *)"\x03\x04", 2);
        if (waited >= (keys ? HANGUP_KEYS_MS : HANGUP_PIPE_MS)) {
            task_kill_serial(s->shell_pid, s->shell_serial);    /* not a later task in its slot */
            break;
        }
        task_sleep(20);
    }
    ssh_wipe(&s->t);            /* keys and the packet buffers (a password may still be in them) */
    release_session(s);
    irq_state_t f = arch_irq_save();
    sessions--;
    arch_irq_restore(f);
}

/* ---- host key and listener ---- */
static bool load_host_key(void)
{
    uint8_t seed[32];
    struct vstat st;
    /* The key decides who clients believe they are talking to: a file that somebody else could have put there
     * is not used, and one that others can read is closed again (its secret may already be known). */
    if (!vfs_stat(HOSTKEY_PATH, &st)) {
        if (st.type != VT_FILE || st.uid != 0) {
            kprintf("[sshd] %s must be a file owned by root: not starting\n", HOSTKEY_PATH);
            return false;
        }
        if (st.mode & 077) {
            kprintf("[sshd] %s was accessible to other users (mode %o), now 0600; delete it to get a new key\n",
                    HOSTKEY_PATH, (unsigned)st.mode);
            vfs_chmod(HOSTKEY_PATH, 0600);
        }
    }
    int fd = vfs_open(HOSTKEY_PATH, VO_READ);
    if (fd >= 0) {
        int n = vfs_read(fd, seed, 32);
        vfs_close(fd);
        if (n != 32) { kprintf("[sshd] %s is damaged\n", HOSTKEY_PATH); return false; }
    } else {
        kprintf("[sshd] generating the ed25519 host key\n");
        random_bytes(seed, 32);
        vfs_mkdir("/etc/ssh");
        fd = vfs_open(HOSTKEY_PATH, VO_WRITE | VO_CREAT | VO_TRUNC);
        if (fd < 0) { kprintf("[sshd] cannot store the host key\n"); return false; }
        vfs_chmod(HOSTKEY_PATH, 0600);              /* before the secret goes in, so it is never readable by others */
        if (vfs_write(fd, seed, 32) != 32) {
            kprintf("[sshd] cannot store the host key\n");
            vfs_close(fd);
            vfs_remove(HOSTKEY_PATH);               /* a short file would read as "damaged" at every later start */
            crypto_wipe(seed, 32);
            return false;
        }
        /* a key that is lost changes the machine's identity for every client */
        if (vfs_fsync(fd)) kprintf("[sshd] the host key may not survive a power cut\n");
        vfs_close(fd);
    }
    crypto_ed25519_key_pair(host_sk, host_pk, seed);     /* wipes the seed */
    crypto_wipe(seed, sizeof(seed));
    return true;
}

static int cmd_sshd(struct tty *t, int argc, char **argv)
{
    struct sockaddr_in addr, peer;
    int one = 1;
    /* Without a network interface there is nothing to serve. Waiting also keeps the host key from
     * being generated before the platform's radio (and with it the hardware RNG) is running. */
    if (!netdev_get(0)) kprintf("[sshd] no network interface, waiting\n");
    while (!netdev_get(0)) task_sleep(10000);
    if (!load_host_key()) { task_sleep(5000); return -1; }
    sshd_config_load();
    static struct net_listener listener;
    uint32_t idle_s = 0;
    int ls = service_listen_fd(&idle_s);            /* started on demand: init listens already */
    if (ls < 0) {
        net_listener_reclaim(&listener);
        ls = net_socket(AF_INET, SOCK_STREAM, 0);
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = lwip_htons(sshd_cfg.port);
        lwip_setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (ls < 0 || lwip_bind(ls, (struct sockaddr *)&addr, sizeof(addr)) || lwip_listen(ls, 10)) {
            kprintf("[sshd] cannot listen on port %d\n", sshd_cfg.port);
            if (ls >= 0) net_close(ls);
            task_sleep(5000);
            return -1;
        }
        net_listener_keep(&listener, ls);
        fw_service_open("sshd", FW_PROTO_TCP, sshd_cfg.port, true);
        kprintf("[sshd] listening on port %d\n", sshd_cfg.port);
    }
    if (idle_s) {                                   /* accept() wakes up now and then to see whether to end */
        struct timeval look = { 1, 0 };
        lwip_setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &look, sizeof(look));
    }
    uint32_t busy = ticks;
    for (;;) {
        socklen_t plen = sizeof(peer);
        int fd = net_accept(ls, (struct sockaddr *)&peer, &plen);
        reap_retired();
        if (fd >= 0 || sessions || has_retired()) busy = ticks;
        else if (idle_s && ticks - busy >= idle_s * 1000u) { service_idle_exit(); return 0; }
        if (fd < 0) { task_sleep(100); continue; }
        if (!net_allowed(peer.sin_addr.s_addr, sshd_cfg.port)) { net_close(fd); continue; }
        /* at most ~20 connections a second: every closed connection leaves a pcb in TIME_WAIT for a few seconds */
        task_sleep(50);
        /* An address that is locked out, or one connection too many that has not logged in yet,
         * is dropped here, before it costs any memory or a key exchange. */
        bool first;
        uint32_t locked = sshd_lockout_remaining(peer.sin_addr.s_addr, &first);
        if (locked) {
            if (first) {
                char who[20];
                ip4addr_ntoa_r((const ip4_addr_t *)&peer.sin_addr, who, sizeof(who));
                kprintf("[sshd] refusing %s: locked out for another %u s\n", who, (unsigned)locked);
            }
            net_close(fd);
            continue;
        }
        if (unauthed >= sshd_cfg.max_startups) { net_close(fd); continue; }
        sshd_config_load();
        struct ssh *s = sessions < MAX_SESSIONS ? kmalloc_owner(sizeof(*s), OWNER_KERNEL) : NULL;
        if (!s) { net_close(fd); continue; }
        memset(s, 0, sizeof(*s));
        s->rx = kmalloc_owner(RX_RING, OWNER_KERNEL);
        s->tx = kmalloc_owner(TX_RING, OWNER_KERNEL);
        if (!s->rx || !s->tx) { drop_rings(s); kfree(s); net_close(fd); continue; }
        s->t.fd = fd;
        s->t.role = SSH_SERVER;
        s->t.version = VERSION;
        s->t.host_sk = host_sk;
        s->t.allow_rekey = true;        /* OpenSSH asks for new keys after 1 GB; we do too, and after an hour */
        memcpy(s->t.host_pk, host_pk, 32);
        sem_init(&s->rx_sem, 0);
        ip4addr_ntoa_r((const ip4_addr_t *)&peer.sin_addr, s->peer, sizeof(s->peer));
        s->peer_addr = peer.sin_addr.s_addr;
        s->grace_deadline = ticks + (uint32_t)sshd_cfg.login_grace * 1000;
        s->t.timed = true;              /* before login the whole exchange shares this one deadline */
        s->t.deadline = s->grace_deadline;
        /* a peer that stops reading must not hold a blocked send past the deadline either */
        struct timeval grace = { sshd_cfg.login_grace, 0 };
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &grace, sizeof(grace));
        /* dead peers after login are noticed by TCP keep-alive */
        int ka = 1, idle = 60, intvl = 10, cnt = 3;       /* seconds */
        lwip_setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof(ka));
        lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        lwip_setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
        irq_state_t f = arch_irq_save();
        sessions++;
        unauthed++;
        arch_irq_restore(f);
        if (task_create("sshd", session_task, s, 8192, 2, NULL) < 0) {
            net_close(fd); drop_rings(s); kfree(s);
            f = arch_irq_save(); sessions--; unauthed--; arch_irq_restore(f);
        }
    }
    return 0;
}

const struct cmd net_service_cmds[] = {
    { "sshd", "", "SSH server (started by init)", cmd_sshd, CMD_ROOT },
    { NULL, NULL, NULL, NULL, 0 }
};
