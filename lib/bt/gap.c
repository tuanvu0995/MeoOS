/* Scanning, connecting, encryption and the list of bonds. While a bond exists and nothing is connected, the
 * host scans and reconnects the first bonded device that advertises, as a keyboard or mouse expects. */
#include "bt_int.h"
#include "crypto.h"

static bool same_addr(const struct bt_addr *a, const struct bt_addr *b)
{
    return a->type == b->type && !memcmp(a->b, b->b, 6);
}

/* The bond of an address: its identity address, or a resolvable private address made with its IRK */
const struct bt_bond *gap_find_bond(struct bt_host *h, const struct bt_addr *a)
{
    for (int i = 0; i < h->nbonds; i++) {
        const struct bt_bond *b = &h->bonds[i];
        if (same_addr(&b->addr, a)) return b;
        if (a->type == 1 && (a->b[5] & 0xC0) == 0x40 && (b->flags & BT_BOND_HAS_IRK)) {
            uint8_t irk[16], prand[3], hash[3], want[3];
            reverse(irk, b->irk, 16);
            reverse(prand, a->b + 3, 3);
            reverse(want, a->b, 3);
            bt_ah(irk, prand, hash);
            if (bt_equal(hash, want, 3)) return b;
        }
    }
    return NULL;
}

struct bt_link *gap_setup_link(struct bt_host *h)
{
    for (int i = 0; i < BT_MAX_LINKS; i++)
        if (h->link[i].state == LINK_CONNECTING || h->link[i].state == LINK_SECURING) return &h->link[i];
    return NULL;
}

struct bt_link *gap_link(struct bt_host *h, uint16_t handle)
{
    for (int i = 0; i < BT_MAX_LINKS; i++)
        if (h->link[i].state > LINK_CONNECTING && h->link[i].handle == handle) return &h->link[i];
    return NULL;
}

static struct bt_link *free_link(struct bt_host *h)
{
    for (int i = 0; i < BT_MAX_LINKS; i++)
        if (h->link[i].state == LINK_IDLE) return &h->link[i];
    return NULL;
}

/* The link that goes to this device, by the address used to connect or its identity */
static struct bt_link *link_to(struct bt_host *h, const struct bt_addr *a)
{
    for (int i = 0; i < BT_MAX_LINKS; i++) {
        struct bt_link *l = &h->link[i];
        if (l->state != LINK_IDLE && (same_addr(&l->identity, a) || same_addr(&l->addr, a))) return l;
    }
    return NULL;
}

/* A bonded device that is not connected: what the host waits for */
static bool waiting_for_bond(struct bt_host *h)
{
    for (int i = 0; i < h->nbonds; i++)
        if (!link_to(h, &h->bonds[i].addr)) return true;
    return false;
}

void gap_update_scan(struct bt_host *h)
{
    bool want = h->ready && !gap_setup_link(h) && free_link(h) && (h->scan_wanted || waiting_for_bond(h));
    if (want == h->scanning) return;
    h->scanning = want;
    if (want) {
        /* active scan (asks for the scan response, where the name often is), 60 ms window every 120 ms
         * while the user looks, every 1.28 s while only waiting for bonded devices */
        uint8_t p[7] = { 1, 0, 0, 0x60, 0x00, 0, 0 };
        put16(p + 1, h->scan_wanted ? 0x00C0 : 0x0800);
        hci_cmd(h, OP_LE_SCAN_PARAM, p, sizeof p);
    }
    uint8_t e[2] = { want, 0 };
    hci_cmd(h, OP_LE_SCAN_ENABLE, e, sizeof e);
}

static void start_connect(struct bt_host *h, const struct bt_addr *a, bool may_pair)
{
    struct bt_link *l = free_link(h);
    memset(l, 0, sizeof *l);
    l->h = h;
    l->state = LINK_CONNECTING;
    l->addr = l->identity = *a;
    l->deadline = h->now + CONNECT_TIMEOUT_MS;
    h->pairing_allowed = may_pair;
    gap_update_scan(h);
    /* scan 60 ms / 30 ms, interval 30-50 ms, no latency, supervision timeout 5 s */
    uint8_t p[25] = { 0x60, 0, 0x30, 0, 0, a->type, 0,0,0,0,0,0, 0, 0x18, 0, 0x28, 0, 0, 0, 0xF4, 0x01 };
    memcpy(p + 6, a->b, 6);
    hci_cmd(h, OP_LE_CREATE_CONN, p, sizeof p);
}

static void reset_link(struct bt_link *l)
{
    struct bt_host *h = l->h;
    if (l->state > LINK_CONNECTING) {
        /* drop what is still queued for it; the controller frees its own buffers with the connection */
        int kept = 0;
        for (int i = 0; i < h->acl_count; i++) {
            struct hci_queued_acl *q = &h->acl[(h->acl_head + i) % ACL_QUEUE];
            if ((get16(q->data) & 0x0FFF) != l->handle) h->acl[(h->acl_head + kept++) % ACL_QUEUE] = *q;
        }
        h->acl_count = kept;
        h->acl_credits += l->inflight;
    }
    memset(l, 0, sizeof *l);        /* wipes pairing secrets */
}

void gap_reset_links(struct bt_host *h)
{
    for (int i = 0; i < BT_MAX_LINKS; i++) reset_link(&h->link[i]);
}

static void link_gone(struct bt_link *l, uint8_t reason)
{
    struct bt_host *h = l->h;
    struct bt_addr a = l->identity;
    reset_link(l);
    bt_emit(h, &(struct bt_event){ .type = BT_EV_DISCONNECTED, .addr = a, .reason = reason });
    gap_update_scan(h);
}

void gap_drop_link(struct bt_link *l, uint8_t reason)
{
    if (l->state == LINK_IDLE || l->state == LINK_CLOSING) return;
    if (l->state == LINK_CONNECTING) {
        link_gone(l, reason);
        return;
    }
    l->state = LINK_CLOSING;
    l->smp.state = 0;
    uint8_t p[3];
    put16(p, l->handle);
    p[2] = 0x13;                    /* "remote user terminated connection" */
    hci_cmd(l->h, OP_DISCONNECT, p, sizeof p);
}

/* The link is encrypted with a key that belongs to this device: find its HID service */
void gap_secured(struct bt_link *l)
{
    l->encrypted = true;
    l->state = LINK_DISCOVERING;
    gatt_start(l);
    gap_update_scan(l->h);          /* setup is over: other bonded devices may connect now */
}

static void connected(struct bt_host *h, const uint8_t *p, size_t len)
{
    struct bt_link *l = gap_setup_link(h);
    if (!l || l->state != LINK_CONNECTING || len < 18) return;
    if (p[0]) { link_gone(l, p[0]); return; }
    l->handle = get16(p + 1) & 0x0FFF;
    l->state = LINK_SECURING;
    l->deadline = 0;
    const struct bt_bond *b = gap_find_bond(h, &l->addr);
    if (b) {
        l->identity = b->addr;
        l->authenticated = b->flags & BT_BOND_MITM;
        uint8_t e[28];
        put16(e, l->handle);
        memcpy(e + 2, b->rand, 8);
        put16(e + 10, b->ediv);
        memcpy(e + 12, b->ltk, 16);
        hci_cmd(h, OP_LE_START_ENC, e, sizeof e);
    } else if (h->pairing_allowed) {
        smp_start(l);
    } else {
        gap_drop_link(l, 0x05);     /* authentication failure */
    }
}

/* Name (0x08, 0x09), appearance (0x19) and the HID service (0x02, 0x03) from advertising data */
static void parse_adv(const uint8_t *d, size_t len, struct bt_event *ev)
{
    for (size_t i = 0; i + 1 < len && d[i] && i + 1 + d[i] <= len; i += 1 + d[i]) {
        uint8_t type = d[i + 1], n = d[i] - 1;
        const uint8_t *v = d + i + 2;
        if (type == 0x09 || (type == 0x08 && !ev->name[0])) {
            size_t c = n < BT_NAME_MAX ? n : BT_NAME_MAX;
            memset(ev->name, 0, sizeof ev->name);
            for (size_t k = 0; k < c; k++) ev->name[k] = v[k] < 0x20 || v[k] == 0x7F ? '?' : (char)v[k];
        } else if (type == 0x19 && n == 2) {
            ev->appearance = get16(v);
        }
    }
}

static void advertising(struct bt_host *h, const uint8_t *p, size_t len)
{
    if (len < 1) return;
    int count = p[0];
    for (size_t i = 1; count-- > 0 && i + 9 <= len; ) {
        uint8_t data_len = p[i + 8];
        if (i + 10 + data_len > len) return;
        struct bt_event ev = { .type = BT_EV_FOUND, .rssi = (int8_t)p[i + 9 + data_len] };
        ev.addr.type = p[i + 1] & 1;
        memcpy(ev.addr.b, p + i + 2, 6);
        parse_adv(p + i + 9, data_len, &ev);
        uint8_t kind = p[i];
        i += 10 + data_len;
        if (gap_setup_link(h)) return;
        const struct bt_bond *b = gap_find_bond(h, &ev.addr);
        if (b && (kind == 0 || kind == 1) && !link_to(h, &b->addr) && free_link(h)) {        /* connectable */
            start_connect(h, &ev.addr, false);
            return;
        }
        if (h->scan_wanted) bt_emit(h, &ev);
    }
}

void gap_event(struct bt_host *h, uint8_t code, const uint8_t *p, size_t len)
{
    struct bt_link *l;
    if (code == 0x3E && len >= 1) {                 /* LE meta event */
        l = gap_setup_link(h);
        if (p[0] == 0x01) {
            connected(h, p + 1, len - 1);
        } else if (p[0] == 0x02) {
            advertising(h, p + 1, len - 1);
        } else if (p[0] == 0x08 && len >= 66 && l) {    /* local P-256 public key */
            if (p[1]) { smp_fail(l, 0x08); return; }
            memcpy(h->own_pk, p + 2, 64);
            smp_local_pk(l);
        } else if (p[0] == 0x09 && len >= 34 && l) {    /* DHKey */
            if (p[1]) smp_fail(l, 0x0B);                /* the peer's point is not on the curve */
            else smp_dhkey(l, p + 2);
        }
    } else if ((code == 0x05 || code == 0x08) && len >= 4) {
        if (!(l = gap_link(h, get16(p + 1) & 0x0FFF))) return;
        if (code == 0x08) smp_encrypted(l, !p[0] && p[3]);      /* encryption change */
        else if (!p[0]) link_gone(l, p[3]);                     /* disconnection complete */
    }
}

int bt_scan(struct bt_host *h, bool on)
{
    if (!h->ready) return -1;
    h->scan_wanted = on;
    if (h->scanning) {                              /* restart with the other duty cycle */
        h->scanning = false;
        uint8_t e[2] = { 0, 0 };
        hci_cmd(h, OP_LE_SCAN_ENABLE, e, sizeof e);
    }
    gap_update_scan(h);
    return 0;
}

int bt_connect(struct bt_host *h, const struct bt_addr *a)
{
    if (!h->ready || gap_setup_link(h) || !free_link(h) || link_to(h, a)) return -1;
    if (h->nbonds == BT_MAX_BONDS && !gap_find_bond(h, a)) return -1;   /* no room for a new bond */
    start_connect(h, a, true);
    return 0;
}

int bt_disconnect(struct bt_host *h, const struct bt_addr *a)
{
    struct bt_link *l = h->ready ? link_to(h, a) : NULL;
    if (!l) return -1;
    if (l->state == LINK_CONNECTING) {
        l->deadline = 0;
        hci_cmd(h, OP_LE_CANCEL_CONN, NULL, 0);
    } else {
        gap_drop_link(l, 0x16);
    }
    return 0;
}

int bt_bond_add(struct bt_host *h, const struct bt_bond *b)
{
    int i = 0;
    while (i < h->nbonds && !same_addr(&h->bonds[i].addr, &b->addr)) i++;
    if (i == BT_MAX_BONDS) return -1;
    h->bonds[i] = *b;
    if (i == h->nbonds) h->nbonds++;
    gap_update_scan(h);
    return 0;
}

int bt_forget(struct bt_host *h, const struct bt_addr *addr)
{
    struct bt_addr copy = *addr, *a = &copy;
    for (int i = 0; i < h->nbonds; i++) {
        if (!same_addr(&h->bonds[i].addr, a)) continue;
        h->bonds[i] = h->bonds[--h->nbonds];
        memset(&h->bonds[h->nbonds], 0, sizeof h->bonds[0]);
        bt_disconnect(h, a);
        gap_update_scan(h);
        return 0;
    }
    return -1;
}
