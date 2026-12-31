/* SSH library: connection protocol (RFC 4254), "session" channels only, for both roles.
 * Several channels per connection, flow control in both directions, requests as callbacks.
 * Not here: port forwarding, X11, agent forwarding. See include/ssh.h. */
#include "kernel.h"
#include "ssh.h"

#define TYPE_MAX 32             /* longest request type handed to the application */

void ssh_conn_init(struct ssh_conn *c, struct ssh_transport *t, const struct ssh_conn_ops *ops, void *ctx, uint32_t window)
{
    memset(c, 0, sizeof(*c));
    c->t = t;
    c->ops = ops;
    c->ctx = ctx;
    c->window = window;
    c->last_rx = ssh_port_ms();
}

static struct ssh_chan *chan_of(struct ssh_conn *c, uint32_t id)
{
    return id < SSH_CHANNELS && c->ch[id].state != SSH_CH_FREE ? &c->ch[id] : NULL;
}

static bool send_simple(struct ssh_conn *c, uint8_t type, uint32_t remote_id)
{
    uint8_t m[8];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    ssh_put_u8(&b, type);
    ssh_put_u32(&b, remote_id);
    return ssh_send(c->t, m, b.len);
}

static void release(struct ssh_conn *c, int ch)
{
    c->ch[ch].state = SSH_CH_FREE;
    if (c->ops && c->ops->closed) c->ops->closed(c, ch);
}

int ssh_chan_open(struct ssh_conn *c)
{
    uint8_t m[32];
    for (int i = 0; i < SSH_CHANNELS; i++) {
        if (c->ch[i].state != SSH_CH_FREE) continue;
        struct ssh_buf b = { m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_CHANNEL_OPEN);
        ssh_put_cstring(&b, "session");
        ssh_put_u32(&b, (uint32_t)i);
        ssh_put_u32(&b, c->window);
        ssh_put_u32(&b, SSH_CHAN_PACKET);
        if (!ssh_send(c->t, m, b.len)) return -1;
        memset(&c->ch[i], 0, sizeof(c->ch[i]));
        c->ch[i].state = SSH_CH_OPENING;
        c->ch[i].window = c->window;
        return i;
    }
    return -1;
}

bool ssh_chan_request(struct ssh_conn *c, int ch, const char *type, bool want_reply, const void *extra, int extra_len)
{
    uint8_t m[256];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    if (c->ch[ch].state != SSH_CH_OPEN || c->ch[ch].close_sent) return false;
    ssh_put_u8(&b, SSH_MSG_CHANNEL_REQUEST);
    ssh_put_u32(&b, c->ch[ch].remote_id);
    ssh_put_cstring(&b, type);
    ssh_put_u8(&b, want_reply);
    ssh_put(&b, extra, extra_len);
    if (b.overflow) return false;
    if (want_reply) c->ch[ch].reply = 0;
    return ssh_send(c->t, m, b.len);
}

int ssh_chan_wait_reply(struct ssh_conn *c, int ch)
{
    while (c->ch[ch].state == SSH_CH_OPEN && !c->ch[ch].reply)
        if (ssh_conn_poll(c, true) < 0) return -1;
    return c->ch[ch].state == SSH_CH_OPEN && c->ch[ch].reply > 0 ? 1 : -1;
}

int ssh_chan_write(struct ssh_conn *c, int ch, const void *data, int n, bool err)
{
    uint8_t m[13 + SSH_CHAN_WRITE];
    struct ssh_chan *k = &c->ch[ch];
    if (c->t->closed || k->state != SSH_CH_OPEN || k->eof_sent || k->close_sent) return -1;
    if (!ssh_can_send(c->t)) return 0;
    if ((uint32_t)n > k->remote_window) n = (int)k->remote_window;
    if ((uint32_t)n > k->remote_max) n = (int)k->remote_max;
    if (n > SSH_CHAN_WRITE) n = SSH_CHAN_WRITE;
    if (n <= 0) return 0;
    struct ssh_buf b = { m, 0, sizeof(m), false };
    ssh_put_u8(&b, err ? SSH_MSG_CHANNEL_EXTENDED_DATA : SSH_MSG_CHANNEL_DATA);
    ssh_put_u32(&b, k->remote_id);
    if (err) ssh_put_u32(&b, 1);                /* SSH_EXTENDED_DATA_STDERR */
    ssh_put_string(&b, data, n);
    k->remote_window -= (uint32_t)n;
    return ssh_send(c->t, m, b.len) ? n : -1;
}

void ssh_chan_consumed(struct ssh_conn *c, int ch, uint32_t n) { c->ch[ch].consumed += n; }

bool ssh_chan_eof(struct ssh_conn *c, int ch)
{
    struct ssh_chan *k = &c->ch[ch];
    if (k->state != SSH_CH_OPEN || k->close_sent) return false;
    if (k->eof_sent) return true;
    k->eof_sent = true;
    return send_simple(c, SSH_MSG_CHANNEL_EOF, k->remote_id);
}

bool ssh_chan_exit_status(struct ssh_conn *c, int ch, uint32_t status)
{
    uint8_t x[4] = { (uint8_t)(status >> 24), (uint8_t)(status >> 16), (uint8_t)(status >> 8), (uint8_t)status };
    return ssh_chan_request(c, ch, "exit-status", false, x, 4);
}

bool ssh_chan_close(struct ssh_conn *c, int ch)
{
    struct ssh_chan *k = &c->ch[ch];
    if (k->state != SSH_CH_OPEN) return false;
    if (!k->close_sent) {
        k->close_sent = true;
        if (!send_simple(c, SSH_MSG_CHANNEL_CLOSE, k->remote_id)) return false;
    }
    if (k->close_rcvd) release(c, ch);
    return true;
}

bool ssh_conn_alive(struct ssh_conn *c, uint32_t idle_ms, int max)
{
    uint8_t m[32];
    if (ssh_port_ms() - c->last_rx < idle_ms * (uint32_t)(c->unanswered + 1)) return true;
    if (c->unanswered >= max) return false;
    if (!ssh_can_send(c->t)) return true;
    struct ssh_buf b = { m, 0, sizeof(m), false };
    ssh_put_u8(&b, SSH_MSG_GLOBAL_REQUEST);
    ssh_put_cstring(&b, "keepalive@openssh.com");
    ssh_put_u8(&b, 1);
    c->unanswered++;
    return ssh_send(c->t, m, b.len);
}

/* A session channel offered by the peer */
static bool peer_open(struct ssh_conn *c, struct ssh_reader *r)
{
    uint8_t m[80];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    int n, slot = -1;
    const uint8_t *type = ssh_get_string(r, &n);
    uint32_t sender = ssh_get_u32(r), window = ssh_get_u32(r), maxp = ssh_get_u32(r);
    if (r->bad) return false;
    for (int i = SSH_CHANNELS - 1; i >= 0; i--)
        if (c->ch[i].state == SSH_CH_FREE) slot = i;
    bool ok = slot >= 0 && ssh_string_is(type, n, "session") && maxp >= 16 && c->ops && c->ops->open;
    if (ok) {
        struct ssh_chan *k = &c->ch[slot];
        memset(k, 0, sizeof(*k));
        k->state = SSH_CH_OPEN;
        k->remote_id = sender;
        k->remote_window = window;
        k->remote_max = maxp;
        k->window = c->window;
        ok = c->ops->open(c, slot);
        if (!ok) k->state = SSH_CH_FREE;
    }
    if (!ok) {
        ssh_put_u8(&b, SSH_MSG_CHANNEL_OPEN_FAILURE);
        ssh_put_u32(&b, sender);
        ssh_put_u32(&b, slot < 0 ? 4 : 1);      /* resource shortage : administratively prohibited */
        ssh_put_cstring(&b, slot < 0 ? "too many channels" : "only session channels are available");
        ssh_put_cstring(&b, "");
    } else {
        ssh_put_u8(&b, SSH_MSG_CHANNEL_OPEN_CONFIRMATION);
        ssh_put_u32(&b, sender);
        ssh_put_u32(&b, (uint32_t)slot);
        ssh_put_u32(&b, c->window);
        ssh_put_u32(&b, SSH_CHAN_PACKET);
    }
    return ssh_send(c->t, m, b.len);
}

static bool peer_request(struct ssh_conn *c, struct ssh_chan *k, int ch, struct ssh_reader *r)
{
    char name[TYPE_MAX];
    int n;
    const uint8_t *type = ssh_get_string(r, &n);
    bool want_reply = ssh_get_u8(r), ok = false;
    if (r->bad) return false;
    if (ssh_string_is(type, n, "exit-status")) {
        uint32_t status = ssh_get_u32(r);
        if (!r->bad) { k->has_exit = true; k->exit_status = status; ok = true; }
    } else if (ssh_string_is(type, n, "exit-signal")) {
        k->has_exit = true;                     /* ended by a signal: reported the way a shell does */
        k->exit_status = 255;
        ok = true;
    } else if (n < TYPE_MAX && c->ops && c->ops->request && !k->close_sent) {
        memcpy(name, type, (size_t)n);
        name[n] = 0;
        ok = c->ops->request(c, ch, name, r);
    }
    if (!want_reply || k->state != SSH_CH_OPEN) return true;
    return send_simple(c, ok ? SSH_MSG_CHANNEL_SUCCESS : SSH_MSG_CHANNEL_FAILURE, k->remote_id);
}

static bool dispatch(struct ssh_conn *c)
{
    struct ssh_transport *t = c->t;
    struct ssh_reader r = { t->payload + 1, t->payload_len - 1, false };
    uint8_t type = t->payload[0], m[8];
    int n;

    switch (type) {
    case SSH_MSG_IGNORE: case SSH_MSG_DEBUG: case SSH_MSG_UNIMPLEMENTED: case SSH_MSG_EXT_INFO:
    case SSH_MSG_REQUEST_SUCCESS: case SSH_MSG_REQUEST_FAILURE:     /* answers to our keep-alive */
        return true;
    case SSH_MSG_DISCONNECT:
        return false;
    case SSH_MSG_KEXINIT:           /* only seen with re-keying off */
        ssh_disconnect(t, 2, "re-keying is not supported");
        return false;
    case SSH_MSG_GLOBAL_REQUEST: {
        ssh_get_string(&r, &n);
        if (ssh_get_u8(&r)) { uint8_t no = SSH_MSG_REQUEST_FAILURE; return ssh_send(t, &no, 1); }
        return true;
    }
    case SSH_MSG_CHANNEL_OPEN:
        return peer_open(c, &r);
    }
    if (type < SSH_MSG_CHANNEL_OPEN_CONFIRMATION || type > SSH_MSG_CHANNEL_FAILURE) {
        struct ssh_buf b = { m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_UNIMPLEMENTED);
        ssh_put_u32(&b, t->seq_in - 1);
        return ssh_send(t, m, b.len);
    }

    /* everything else names one of our channels */
    uint32_t id = ssh_get_u32(&r);
    struct ssh_chan *k = chan_of(c, id);
    int ch = (int)id;
    if (r.bad || !k) return false;
    switch (type) {
    case SSH_MSG_CHANNEL_OPEN_CONFIRMATION:
        if (k->state != SSH_CH_OPENING) return false;
        k->remote_id = ssh_get_u32(&r);
        k->remote_window = ssh_get_u32(&r);
        k->remote_max = ssh_get_u32(&r);
        k->state = SSH_CH_OPEN;
        return !r.bad;
    case SSH_MSG_CHANNEL_OPEN_FAILURE:
        if (k->state != SSH_CH_OPENING) return false;
        release(c, ch);
        return true;
    }
    if (k->state != SSH_CH_OPEN) return false;
    switch (type) {
    case SSH_MSG_CHANNEL_WINDOW_ADJUST: {
        uint32_t add = ssh_get_u32(&r);
        if (r.bad || k->remote_window + add < add) return false;
        k->remote_window += add;
        return true;
    }
    case SSH_MSG_CHANNEL_DATA: case SSH_MSG_CHANNEL_EXTENDED_DATA: {
        bool err = type == SSH_MSG_CHANNEL_EXTENDED_DATA;
        uint32_t kind = err ? ssh_get_u32(&r) : 0;
        const uint8_t *data = ssh_get_string(&r, &n);
        if (r.bad || k->eof_rcvd) return false;
        /* The window never exceeds what the application said it can take, so an honest peer cannot overflow
         * it. Dropping the excess silently would corrupt a file transfer. */
        if ((uint32_t)n > k->window) { ssh_disconnect(t, 2, "channel window exceeded"); return false; }
        k->window -= (uint32_t)n;
        if (k->close_sent || (err && kind != 1) || !c->ops || !c->ops->data) k->consumed += (uint32_t)n;
        else c->ops->data(c, ch, data, n, err);
        return true;
    }
    case SSH_MSG_CHANNEL_EOF:
        k->eof_rcvd = true;
        if (!k->close_sent && c->ops && c->ops->eof) c->ops->eof(c, ch);
        return true;
    case SSH_MSG_CHANNEL_CLOSE:
        k->close_rcvd = true;
        if (!k->close_sent) {
            k->close_sent = true;
            if (!send_simple(c, SSH_MSG_CHANNEL_CLOSE, k->remote_id)) return false;
        }
        release(c, ch);
        return true;
    case SSH_MSG_CHANNEL_REQUEST:
        return peer_request(c, k, ch, &r);
    case SSH_MSG_CHANNEL_SUCCESS:
        k->reply = 1;
        return true;
    case SSH_MSG_CHANNEL_FAILURE:
        k->reply = -1;
        return true;
    }
    return false;
}

int ssh_conn_poll(struct ssh_conn *c, bool wait)
{
    struct ssh_transport *t = c->t;
    int r = ssh_recv(t, wait);
    if (r < 0) return -1;
    if (r > 0) {
        c->last_rx = ssh_port_ms();
        c->unanswered = 0;
        if (!dispatch(c)) { t->closed = true; return -1; }
    }
    /* give the peer more window once the application has dealt with what it sent */
    for (int i = 0; i < SSH_CHANNELS && ssh_can_send(t); i++) {
        struct ssh_chan *k = &c->ch[i];
        uint8_t m[12];
        if (k->state != SSH_CH_OPEN || k->close_sent || k->eof_rcvd || k->consumed < c->window / 4 || !k->consumed) continue;
        struct ssh_buf b = { m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_CHANNEL_WINDOW_ADJUST);
        ssh_put_u32(&b, k->remote_id);
        ssh_put_u32(&b, k->consumed);
        k->window += k->consumed;
        k->consumed = 0;
        if (!ssh_send(t, m, b.len)) return -1;
    }
    return t->closed ? -1 : r;
}
