/* The Host Controller Interface: the command queue (one command outstanding), ACL data with the
 * controller's buffer accounting, adapter start-up, and the entry points of bt.h. */
#include "bt_int.h"

static struct bt_host hosts[BT_MAX_HOSTS];

/* Start-up, one command per step, in this order */
enum { INIT_RESET, INIT_VENDOR, INIT_EVENT_MASK, INIT_LE_EVENT_MASK, INIT_COMMANDS, INIT_ADDR,
       INIT_LE_BUFFER, INIT_BUFFER, INIT_DONE };

void bt_emit(struct bt_host *h, struct bt_event *ev)
{
    h->cfg.event(h->cfg.arg, ev);
}

void hci_fail(struct bt_host *h)
{
    if (h->failed) return;
    h->failed = true;
    h->ready = false;
    h->cmd_count = 0;
    h->cmd_wait = 0;
    h->acl_count = 0;
    gap_reset_links(h);
    bt_emit(h, &(struct bt_event){ .type = BT_EV_FAILED });
}

static void send_next_cmd(struct bt_host *h)
{
    if (h->cmd_wait || !h->cmd_count) return;
    struct hci_queued_cmd *c = &h->cmd[h->cmd_head];
    uint8_t pkt[3 + HCI_CMD_DATA];
    put16(pkt, c->opcode);
    pkt[2] = c->len;
    memcpy(pkt + 3, c->data, c->len);
    h->cmd_wait = c->opcode;
    h->cmd_deadline = h->now + HCI_TIMEOUT_MS;
    h->cmd_head = (h->cmd_head + 1) % HCI_CMD_QUEUE;
    h->cmd_count--;
    if (h->t->ops->send(h->t, HCI_PKT_COMMAND, pkt, 3u + pkt[2]) < 0) hci_fail(h);
}

void hci_cmd(struct bt_host *h, uint16_t opcode, const void *data, uint8_t len)
{
    if (h->failed) return;
    if (h->cmd_count == HCI_CMD_QUEUE || len > HCI_CMD_DATA) { hci_fail(h); return; }
    struct hci_queued_cmd *c = &h->cmd[(h->cmd_head + h->cmd_count++) % HCI_CMD_QUEUE];
    c->opcode = opcode;
    c->len = len;
    if (len) memcpy(c->data, data, len);
    send_next_cmd(h);
}

/* A vendor command is longer than the queue holds and nothing else is queued at this point: send it directly */
static void send_vendor_cmd(struct bt_host *h, const struct hci_cmd *c)
{
    uint8_t pkt[3 + 255];
    put16(pkt, c->opcode);
    pkt[2] = c->len;
    memcpy(pkt + 3, c->data, c->len);
    h->cmd_wait = c->opcode;
    h->cmd_deadline = h->now + HCI_TIMEOUT_MS;
    if (h->t->ops->send(h->t, HCI_PKT_COMMAND, pkt, 3u + c->len) < 0) hci_fail(h);
}

static void acl_flush(struct bt_host *h)
{
    while (h->acl_count && h->acl_credits > 0) {
        struct hci_queued_acl *a = &h->acl[h->acl_head];
        h->acl_head = (h->acl_head + 1) % ACL_QUEUE;
        h->acl_count--;
        h->acl_credits--;
        struct bt_link *l = gap_link(h, get16(a->data) & 0x0FFF);
        if (l) l->inflight++;
        if (h->t->ops->send(h->t, HCI_PKT_ACL, a->data, a->len) < 0) { hci_fail(h); return; }
    }
}

/* One L2CAP PDU, cut into as many ACL packets as the controller's buffer size asks for */
void hci_acl_send(struct bt_link *l, uint16_t cid, const void *data, uint16_t len)
{
    struct bt_host *h = l->h;
    uint8_t pdu[4 + L2CAP_RX_MAX];
    if (h->failed || l->state <= LINK_CONNECTING || len > L2CAP_RX_MAX) return;
    put16(pdu, len);
    put16(pdu + 2, cid);
    memcpy(pdu + 4, data, len);
    uint16_t chunk = h->acl_mtu < ACL_DATA ? h->acl_mtu : ACL_DATA;
    /* a device that floods us loses answers, it does not take the adapter down */
    if (!chunk || h->acl_count + (len + 4 + chunk - 1) / chunk > ACL_QUEUE) return;
    for (uint16_t off = 0, total = len + 4; off < total; ) {
        uint16_t n = total - off < chunk ? total - off : chunk;
        struct hci_queued_acl *a = &h->acl[(h->acl_head + h->acl_count++) % ACL_QUEUE];
        put16(a->data, (uint16_t)(l->handle | (off ? 0x1000 : 0)));
        put16(a->data + 2, n);
        memcpy(a->data + 4, pdu + off, n);
        a->len = 4 + n;
        off += n;
    }
    acl_flush(h);
}

/* Sends the command of the current start-up step, skipping the steps that have none */
static void init_run(struct bt_host *h, const uint8_t *ret, size_t ret_len)
{
    static const uint8_t mask[8] = { 0x90, 0x80, 0x00, 0x02, 0x00, 0x00, 0x00, 0x20 };
    /* connection complete, advertising report, P-256 key complete, DHKey complete */
    static const uint8_t le_mask[8] = { 0x83, 0x01 };
    switch (h->init_step) {
    case INIT_RESET:
        hci_cmd(h, 0x0C03, NULL, 0);
        return;
    case INIT_VENDOR: {
        struct hci_cmd c;
        c.wait_ms = 0;
        int more = h->vendor ? h->vendor->next(h->t, ret, ret_len, &c) : 0;
        if (more < 0) { hci_fail(h); return; }
        if (more > 0 && c.wait_ms) {
            h->vendor_cmd = c;
            h->vendor_due = (h->now + c.wait_ms) | 1;       /* 0 means none */
            return;
        }
        if (more > 0) { send_vendor_cmd(h, &c); return; }
        h->init_step = INIT_EVENT_MASK;
    }   /* fall through */
    case INIT_EVENT_MASK:
        /* disconnection, encryption change, command complete and status, hardware error, completed
         * packets, LE meta */
        hci_cmd(h, 0x0C01, mask, sizeof mask);
        return;
    case INIT_LE_EVENT_MASK: hci_cmd(h, 0x2001, le_mask, sizeof le_mask); return;
    case INIT_COMMANDS:      hci_cmd(h, 0x1002, NULL, 0); return;
    case INIT_ADDR:          hci_cmd(h, 0x1009, NULL, 0); return;
    case INIT_LE_BUFFER:     hci_cmd(h, 0x2002, NULL, 0); return;
    case INIT_BUFFER:        hci_cmd(h, 0x1005, NULL, 0); return;
    default:
        h->ready = true;
        bt_emit(h, &(struct bt_event){ .type = BT_EV_READY });
        gap_update_scan(h);
    }
}

/* 'ret' are the return parameters after the status byte */
static void init_complete(struct bt_host *h, uint8_t status, const uint8_t *ret, size_t len)
{
    if (status) { hci_fail(h); return; }
    switch (h->init_step) {
    case INIT_VENDOR:
        init_run(h, ret, len);
        return;
    case INIT_COMMANDS:
        h->has_p256 = len >= 35 && (ret[34] & 0x06) == 0x06;
        break;
    case INIT_ADDR:
        if (len < 6) { hci_fail(h); return; }
        h->own.type = 0;
        memcpy(h->own.b, ret, 6);
        break;
    case INIT_LE_BUFFER:
        if (len < 3) { hci_fail(h); return; }
        h->acl_mtu = get16(ret);
        h->acl_credits = ret[2];
        if (h->acl_mtu && h->acl_credits) h->init_step++;       /* no need to ask for the shared buffers */
        break;
    case INIT_BUFFER:
        if (len < 7 || !get16(ret) || !get16(ret + 3)) { hci_fail(h); return; }
        h->acl_mtu = get16(ret);
        h->acl_credits = get16(ret + 3);
        break;
    default:
        break;
    }
    h->init_step++;
    init_run(h, NULL, 0);
}

static void command_done(struct bt_host *h, uint16_t opcode, uint8_t status, const uint8_t *ret, size_t len,
                         bool completed)
{
    if (!h->cmd_wait || opcode != h->cmd_wait) return;
    h->cmd_wait = 0;
    if (!h->ready) {
        init_complete(h, status, ret, len);
    } else if (status) {
        /* only one link is being set up at a time, so the failed command was for it */
        struct bt_link *l = gap_setup_link(h);
        if (opcode == OP_LE_SCAN_ENABLE && completed) h->scanning = false;
        else if (!l) {}
        else if (opcode == OP_LE_CREATE_CONN) gap_drop_link(l, status);
        else if (opcode == OP_LE_START_ENC) smp_encrypted(l, false);
        else if (opcode == OP_LE_READ_P256 || opcode == OP_LE_DHKEY) smp_fail(l, 0x08);
    }
    send_next_cmd(h);
}

static void event(struct bt_host *h, const uint8_t *d, size_t len)
{
    if (len < 2 || len != 2u + d[1]) return;
    uint8_t code = d[0];
    const uint8_t *p = d + 2;
    len -= 2;
    switch (code) {
    case 0x0E:                      /* command complete */
        if (len >= 3) command_done(h, get16(p + 1), len > 3 ? p[3] : 0, p + 4, len > 4 ? len - 4 : 0, true);
        break;
    case 0x0F:                      /* command status: the result of a slow command comes as an event */
        if (len >= 4) command_done(h, get16(p + 2), p[0], NULL, 0, false);
        break;
    case 0x10:                      /* hardware error */
        hci_fail(h);
        break;
    case 0x13:                      /* number of completed packets */
        for (int i = 0; len && i < p[0] && 1 + 4u * i + 4 <= len; i++) {
            struct bt_link *l = gap_link(h, get16(p + 1 + 4 * i) & 0x0FFF);
            if (!l) continue;
            int n = get16(p + 3 + 4 * i);
            if (n > l->inflight) n = l->inflight;
            l->inflight -= n;
            h->acl_credits += n;
        }
        acl_flush(h);
        break;
    default:
        if (h->ready) gap_event(h, code, p, len);
    }
}

struct bt_host *bt_host_open(struct hci_transport *t, const struct bt_config *cfg)
{
    for (int i = 0; i < BT_MAX_HOSTS; i++) {
        struct bt_host *h = &hosts[i];
        if (h->used) continue;
        memset(h, 0, sizeof *h);
        h->used = true;
        h->t = t;
        h->cfg = *cfg;
        h->now = cfg->now_ms;
        for (int v = 0; v < cfg->nvendors && !h->vendor; v++)
            if (cfg->vendors[v]->match(t->vendor, t->product)) h->vendor = cfg->vendors[v];
        init_run(h, NULL, 0);
        return h;
    }
    return NULL;
}

void bt_host_close(struct bt_host *h)
{
    memset(h, 0, sizeof *h);        /* also wipes the keys */
}

void bt_host_rx(struct bt_host *h, uint8_t type, const uint8_t *data, size_t len)
{
    if (h->failed) return;
    if (type == HCI_PKT_EVENT) {
        event(h, data, len);
    } else if (type == HCI_PKT_ACL && h->ready && len >= 4 && len == 4u + get16(data + 2)) {
        l2cap_acl(h, get16(data), data + 4, len - 4);
    }
}

void bt_host_tick(struct bt_host *h, uint32_t now_ms)
{
    h->now = now_ms;
    if (h->failed) return;
    if (h->cmd_wait && expired(now_ms, h->cmd_deadline)) { hci_fail(h); return; }
    if (expired(now_ms, h->vendor_due)) {
        h->vendor_due = 0;
        send_vendor_cmd(h, &h->vendor_cmd);
    }
    for (int i = 0; i < BT_MAX_LINKS; i++) {
        struct bt_link *l = &h->link[i];
        if (l->smp.state && expired(now_ms, l->smp.deadline)) {
            smp_fail(l, 0x08);
        } else if (l->state == LINK_DISCOVERING && expired(now_ms, l->gatt.deadline)) {
            gap_drop_link(l, 0x08);
        } else if (l->state == LINK_CONNECTING && expired(now_ms, l->deadline)) {
            l->deadline = 0;
            hci_cmd(h, OP_LE_CANCEL_CONN, NULL, 0);     /* answered by a connection complete with an error */
        }
    }
}

/* The earlier of 'wait' (0: none) and what is left until 'deadline' (0: not running) */
static uint32_t sooner(uint32_t wait, uint32_t now, uint32_t deadline)
{
    if (!deadline) return wait;
    uint32_t left = expired(now, deadline) ? 1 : deadline - now;
    return !wait || left < wait ? left : wait;
}

/* The same timeouts, under the same conditions, as bt_host_tick() runs */
uint32_t bt_host_wait_ms(const struct bt_host *h, uint32_t now_ms)
{
    if (h->failed) return 0;
    uint32_t wait = h->cmd_wait ? sooner(0, now_ms, h->cmd_deadline) : 0;
    wait = sooner(wait, now_ms, h->vendor_due);
    for (int i = 0; i < BT_MAX_LINKS; i++) {
        const struct bt_link *l = &h->link[i];
        if (l->smp.state) wait = sooner(wait, now_ms, l->smp.deadline);
        if (l->state == LINK_DISCOVERING) wait = sooner(wait, now_ms, l->gatt.deadline);
        if (l->state == LINK_CONNECTING) wait = sooner(wait, now_ms, l->deadline);
    }
    return wait;
}
