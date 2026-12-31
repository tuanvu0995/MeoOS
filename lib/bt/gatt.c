/* The part of ATT and GATT that a HID over GATT host needs: find the HID service, its report map and its
 * input reports, subscribe to them, and turn notifications into input events. The default ATT MTU of 23 is
 * kept. Bluetooth says the host must only do this on an encrypted link: gap.c guarantees it. */
#include "bt_int.h"

enum { GATT_OFF, GATT_SERVICE, GATT_CHARS, GATT_DESCS, GATT_REFS, GATT_MAP, GATT_SUBSCRIBE, GATT_DONE };

#define ATT_MTU               23
#define UUID_PRIMARY_SERVICE  0x2800
#define UUID_CHARACTERISTIC   0x2803
#define UUID_CCCD             0x2902
#define UUID_REPORT_REF       0x2908
#define UUID_HID_SERVICE      0x1812
#define UUID_REPORT_MAP       0x2A4B
#define UUID_REPORT           0x2A4D
#define REPORT_INPUT          1

static void request(struct bt_link *l, const uint8_t *pdu, uint16_t len)
{
    l->gatt.deadline = l->h->now + ATT_TIMEOUT_MS;
    hci_acl_send(l, CID_ATT, pdu, len);
}

static void read_handle(struct bt_link *l, uint16_t handle, uint16_t offset)
{
    uint8_t p[5] = { offset ? 0x0C : 0x0A };
    put16(p + 1, handle);
    put16(p + 3, offset);
    request(l, p, offset ? 5 : 3);
}

static void read_chars(struct bt_link *l)
{
    uint8_t p[7] = { 0x08 };
    put16(p + 1, l->gatt.next);
    put16(p + 3, l->gatt.svc_end);
    put16(p + 5, UUID_CHARACTERISTIC);
    request(l, p, sizeof p);
}

static void advance(struct bt_link *l);

/* Descriptors of the report characteristics, one characteristic after the other */
static void find_descs(struct bt_link *l)
{
    struct gatt *g = &l->gatt;
    for (; g->cur < g->nrep; g->cur++, g->next = 0) {
        struct gatt_report *r = &g->rep[g->cur];
        uint16_t from = g->next ? g->next : (uint16_t)(r->value + 1);
        if (from <= r->value || from > r->end) continue;
        uint8_t p[5] = { 0x04 };
        put16(p + 1, from);
        put16(p + 3, r->end);
        request(l, p, sizeof p);
        return;
    }
    advance(l);
}

static void read_refs(struct bt_link *l)
{
    struct gatt *g = &l->gatt;
    for (; g->cur < g->nrep; g->cur++)
        if (g->rep[g->cur].ref) { read_handle(l, g->rep[g->cur].ref, 0); return; }
    advance(l);
}

static void subscribe(struct bt_link *l)
{
    struct gatt *g = &l->gatt;
    for (; g->cur < g->nrep; g->cur++) {
        struct gatt_report *r = &g->rep[g->cur];
        if (r->type != REPORT_INPUT || !r->cccd) continue;
        uint8_t p[5] = { 0x12, 0, 0, 0x01, 0x00 };      /* enable notifications */
        put16(p + 1, r->cccd);
        request(l, p, sizeof p);
        return;
    }
    advance(l);
}

static void advance(struct bt_link *l)
{
    struct gatt *g = &l->gatt;
    g->cur = 0;
    g->next = 0;
    switch (++g->step) {
    case GATT_CHARS:
        g->next = g->svc_start;
        read_chars(l);
        break;
    case GATT_DESCS:
        if (!g->map_handle || !g->nrep) { gap_drop_link(l, 0x1A); return; }
        find_descs(l);
        break;
    case GATT_REFS:      read_refs(l); break;
    case GATT_MAP:       read_handle(l, g->map_handle, 0); break;
    case GATT_SUBSCRIBE:
        hid_parse(&g->fields, g->map, g->map_len);
        if (!g->fields.n) { gap_drop_link(l, 0x1A); return; }
        subscribe(l);
        break;
    default:
        l->state = LINK_READY;
        bt_emit(l->h, &(struct bt_event){ .type = BT_EV_CONNECTED, .addr = l->identity });
    }
}

void gatt_start(struct bt_link *l)
{
    struct gatt *g = &l->gatt;
    memset(g, 0, sizeof *g);
    g->step = GATT_SERVICE;
    uint8_t p[9] = { 0x06, 1, 0, 0xFF, 0xFF };
    put16(p + 5, UUID_PRIMARY_SERVICE);
    put16(p + 7, UUID_HID_SERVICE);
    request(l, p, sizeof p);
}

static void chars(struct bt_link *l, const uint8_t *p, size_t len)
{
    struct gatt *g = &l->gatt;
    size_t each = p[1];
    if (each != 7 && each != 21) { advance(l); return; }
    uint16_t last = 0;
    for (size_t i = 2; i + each <= len; i += each) {
        uint16_t decl = get16(p + i), value = get16(p + i + 3);
        if (decl < g->next || decl > g->svc_end) break;
        last = decl;
        if (g->nrep && g->rep[g->nrep - 1].end >= decl) g->rep[g->nrep - 1].end = decl - 1;
        if (each != 7) continue;                        /* a 128-bit type: not ours */
        uint16_t uuid = get16(p + i + 5);
        if (uuid == UUID_REPORT_MAP) g->map_handle = value;
        else if (uuid == UUID_REPORT && g->nrep < HID_REPORTS_MAX)
            g->rep[g->nrep++] = (struct gatt_report){ .value = value, .end = g->svc_end };
    }
    if (!last || last >= g->svc_end) { advance(l); return; }    /* handles must go up, or we would loop */
    g->next = last + 1;
    read_chars(l);
}

static void descs(struct bt_link *l, const uint8_t *p, size_t len)
{
    struct gatt *g = &l->gatt;
    struct gatt_report *r = &g->rep[g->cur];
    uint16_t from = g->next ? g->next : (uint16_t)(r->value + 1), last = 0;
    for (size_t i = 2; p[1] == 1 && i + 4 <= len; i += 4) {
        uint16_t handle = get16(p + i), uuid = get16(p + i + 2);
        if (handle < from || handle > r->end) break;
        last = handle;
        if (uuid == UUID_CCCD) r->cccd = handle;
        else if (uuid == UUID_REPORT_REF) r->ref = handle;
    }
    if (!last || last >= r->end) { g->cur++; g->next = 0; }
    else g->next = last + 1;
    find_descs(l);
}

static void value(struct bt_link *l, const uint8_t *v, size_t n)
{
    struct gatt *g = &l->gatt;
    if (g->step == GATT_REFS) {
        if (n >= 2) { g->rep[g->cur].id = v[0]; g->rep[g->cur].type = v[1]; }
        g->cur++;
        read_refs(l);
    } else if (g->step == GATT_MAP) {
        size_t room = HID_MAP_MAX - g->map_len, c = n < room ? n : room;
        memcpy(g->map + g->map_len, v, c);
        g->map_len += (uint16_t)c;
        if (n == ATT_MTU - 1 && g->map_len < HID_MAP_MAX) read_handle(l, g->map_handle, g->map_len);
        else advance(l);
    }
}

static void notification(struct bt_link *l, const uint8_t *p, size_t len)
{
    struct gatt *g = &l->gatt;
    if (l->state != LINK_READY || len < 3) return;
    for (int i = 0; i < g->nrep; i++) {
        if (g->rep[i].value != get16(p + 1) || g->rep[i].type != REPORT_INPUT) continue;
        struct bt_input in;
        /* Keys count as the machine's own keyboard, at system prompts too: only a device paired with a passkey
         * may send them. Dropping every one of its keyboard reports also means that none stays held down. */
        if (hid_decode(&g->fields, g->rep[i].id, p + 3, len - 3, &in) &&
            (l->authenticated || in.kind != BT_INPUT_KEYBOARD))
            bt_emit(l->h, &(struct bt_event){ .type = BT_EV_INPUT, .addr = l->identity, .input = &in });
        return;
    }
}

static void error(struct bt_link *l, const uint8_t *p, size_t len)
{
    struct gatt *g = &l->gatt;
    if (len != 5) return;
    bool end_of_list = p[4] == 0x0A;                    /* attribute not found */
    if (g->step == GATT_CHARS && end_of_list) advance(l);
    else if (g->step == GATT_DESCS && end_of_list) { g->cur++; g->next = 0; find_descs(l); }
    else if (g->step == GATT_MAP && g->map_len && (p[4] == 0x07 || p[4] == 0x0B)) advance(l);  /* read past the end */
    else gap_drop_link(l, 0x1A);                        /* no HID service, or it refuses us */
}

void gatt_rx(struct bt_link *l, const uint8_t *p, size_t len)
{
    struct gatt *g = &l->gatt;
    if (!len || len > ATT_MTU) return;
    uint8_t op = p[0];
    if (op == 0x1B) { notification(l, p, len); return; }
    if (op == 0x1D) { uint8_t c = 0x1E; hci_acl_send(l, CID_ATT, &c, 1); return; }
    if (op == 0x02) {                                   /* the peer asks for the MTU */
        uint8_t r[3] = { 0x03, ATT_MTU, 0 };
        hci_acl_send(l, CID_ATT, r, sizeof r);
        return;
    }
    if (op == 0x04 || op == 0x06 || op == 0x08 || op == 0x0A || op == 0x0C || op == 0x10 || op == 0x12 ||
        op == 0x16 || op == 0x18) {                     /* we are not a server */
        uint8_t r[5] = { 0x01, op, 0, 0, 0x06 };
        hci_acl_send(l, CID_ATT, r, sizeof r);
        return;
    }
    if (g->step == GATT_OFF || g->step == GATT_DONE || l->state != LINK_DISCOVERING) return;
    if (op == 0x01) error(l, p, len);
    else if (op == 0x07 && g->step == GATT_SERVICE && len >= 5) {
        g->svc_start = get16(p + 1);
        g->svc_end = get16(p + 3);
        if (!g->svc_start || g->svc_end < g->svc_start) gap_drop_link(l, 0x1A);
        else advance(l);
    } else if (op == 0x09 && g->step == GATT_CHARS && len >= 2) chars(l, p, len);
    else if (op == 0x05 && g->step == GATT_DESCS && len >= 2) descs(l, p, len);
    else if (op == 0x0B && (g->step == GATT_REFS || g->step == GATT_MAP)) value(l, p + 1, len - 1);
    else if (op == 0x0D && g->step == GATT_MAP) value(l, p + 1, len - 1);
    else if (op == 0x13 && g->step == GATT_SUBSCRIBE) { g->cur++; subscribe(l); }
}
