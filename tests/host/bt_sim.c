/* See bt_sim.h. The peripheral uses the functions of lib/bt/crypto.c, which bt_crypto_test.c checks against
 * published vectors; the elliptic-curve step, which a real controller does, is faked: both sides get the
 * same bytes made from the two public keys. */
#include <stdio.h>
#include <stdlib.h>
#include "bt_sim.h"
#include "../../lib/bt/crypto.h"

#define HANDLE 0x0040               /* the second peripheral gets the next one */

static const uint8_t host_addr[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
/* static random addresses, by kind */
static const uint8_t dev_addrs[2][6] = { { 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xC6 },
                                         { 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xC7 } };
#define dev_addr dev_addrs[s->kind]

void sim_random(void *arg, uint8_t *out, size_t len)
{
    static uint32_t x = 0x12345678;
    (void)arg;
    for (size_t i = 0; i < len; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; out[i] = (uint8_t)x; }
}

static void push(struct sim *s, uint8_t type, const uint8_t *d, size_t len)
{
    s = s->main;
    if (s->qcount == 64 || len > sizeof s->q[0].data) { fprintf(stderr, "sim queue full\n"); abort(); }
    int i = (s->qhead + s->qcount++) % 64;
    s->q[i].type = type;
    s->q[i].len = (uint16_t)len;
    memcpy(s->q[i].data, d, len);
}

static void event(struct sim *s, uint8_t code, const uint8_t *p, size_t len)
{
    uint8_t e[260] = { code, (uint8_t)len };
    memcpy(e + 2, p, len);
    push(s, HCI_PKT_EVENT, e, len + 2);
}

static void complete(struct sim *s, uint16_t op, const uint8_t *ret, size_t len)
{
    uint8_t p[4 + 248] = { 1, (uint8_t)op, (uint8_t)(op >> 8), 0 };     /* up to Read Local Name */
    if (len) memcpy(p + 4, ret, len);
    event(s, 0x0E, p, len + 4);
}

static void status(struct sim *s, uint16_t op)
{
    uint8_t p[4] = { 0, 1, (uint8_t)op, (uint8_t)(op >> 8) };
    event(s, 0x0F, p, sizeof p);
}

/* one L2CAP PDU to the host, in ACL packets of the smallest legal size */
static void to_host(struct sim *s, uint16_t cid, const uint8_t *d, uint16_t len)
{
    uint8_t pdu[140];
    put16(pdu, len);
    put16(pdu + 2, cid);
    memcpy(pdu + 4, d, len);
    for (uint16_t off = 0; off < len + 4; off += 27) {
        uint16_t n = len + 4 - off < 27 ? len + 4 - off : 27;
        uint8_t a[31];
        put16(a, (uint16_t)(s->handle | (off ? 0x1000 : 0x2000)));
        put16(a + 2, n);
        memcpy(a + 4, pdu + off, n);
        push(s, HCI_PKT_ACL, a, n + 4u);
    }
}

static void smp_send(struct sim *s, uint8_t code, const uint8_t *d, uint16_t len)
{
    uint8_t p[66] = { code };
    memcpy(p + 1, d, len);
    to_host(s, CID_SMP, p, len + 1);
}

static void smp_send16(struct sim *s, uint8_t code, const uint8_t msb[16])
{
    uint8_t le[16];
    reverse(le, msb, 16);
    smp_send(s, code, le, 16);
}

static void addresses(struct sim *s, uint8_t a[7], uint8_t b[7])
{
    a[0] = 0; reverse(a + 1, host_addr, 6);
    b[0] = 1; reverse(b + 1, dev_addr, 6);
}

/* Does pairing use a passkey? */
static bool with_passkey(const struct sim *s) { return s->kind == SIM_KEYBOARD && !s->just_works; }

static void passkey(struct sim *s, uint8_t out[16])
{
    memset(out, 0, 16);
    if (!with_passkey(s)) return;
    out[13] = (uint8_t)(s->typed >> 16); out[14] = (uint8_t)(s->typed >> 8); out[15] = (uint8_t)s->typed;
}

static void confirm_value(struct sim *s, bool from_host, const uint8_t random[16], uint8_t out[16])
{
    if (s->sc) {
        uint8_t ax[32], bx[32];
        reverse(ax, s->host_pk, 32);
        reverse(bx, s->pk, 32);
        uint8_t z = with_passkey(s) ? (uint8_t)(0x80 | ((s->typed >> s->bit) & 1)) : 0;
        if (from_host) bt_f4(ax, bx, random, z, out);
        else bt_f4(bx, ax, random, z, out);
    } else {
        uint8_t tk[16], preq[7], pres[7], ia[6], ra[6];
        passkey(s, tk);
        reverse(preq, s->preq, 7);
        reverse(pres, s->pres, 7);
        reverse(ia, host_addr, 6);
        reverse(ra, dev_addr, 6);
        bt_c1(tk, random, preq, pres, 0, ia, 1, ra, out);
    }
}

static void pairing(struct sim *s, const uint8_t *p, size_t len)
{
    uint8_t code = p[0], v[16];
    p++;
    if (code == 1) {                                /* pairing request */
        s->pairings++;
        memcpy(s->preq, p - 1, 7);
        uint8_t rsp[7] = { 2, with_passkey(s) ? 2 : 3, 0, (uint8_t)(1 | (s->sc ? 8 : 0)), s->key_size, 0, 3 };
        memcpy(s->pres, rsp, 7);
        s->bit = 0;
        smp_send(s, 2, rsp + 1, 6);
    } else if (code == 12) {                        /* public key */
        memcpy(s->host_pk, p, 64);
        sim_random(NULL, s->pk, 64);
        if (s->reflect_key) memcpy(s->pk, p, 64);
        smp_send(s, 12, s->pk, 64);
        if (!with_passkey(s)) {                     /* just works: commit at once */
            sim_random(NULL, s->nb, 16);
            confirm_value(s, false, s->nb, v);
            smp_send16(s, 3, v);
        }
    } else if (code == 3) {                         /* the host's confirm */
        reverse(s->host_confirm, p, 16);
        sim_random(NULL, s->nb, 16);
        confirm_value(s, false, s->nb, v);
        smp_send16(s, 3, v);
    } else if (code == 4) {                         /* the host's random */
        reverse(s->na, p, 16);
        if (!s->sc || with_passkey(s)) {
            confirm_value(s, true, s->na, v);
            if (memcmp(v, s->host_confirm, 16)) { uint8_t why = 4; smp_send(s, 5, &why, 1); return; }
        }
        smp_send16(s, 4, s->nb);
        if (s->sc) {
            s->bit++;
        } else {
            uint8_t tk[16], stk[16];
            passkey(s, tk);
            bt_s1(tk, s->nb, s->na, stk);
            reverse(s->ltk, stk, 16);
            s->have_ltk = true;
        }
    } else if (code == 13) {                        /* DHKey check */
        uint8_t a[7], b[7], r[16], ltk[16], e[16];
        addresses(s, a, b);
        passkey(s, r);
        bt_f5(s->dhkey, s->na, s->nb, a, b, s->mackey, ltk);
        uint8_t io_a[3] = { s->preq[3], s->preq[2], s->preq[1] }, io_b[3] = { s->pres[3], s->pres[2], s->pres[1] };
        bt_f6(s->mackey, s->na, s->nb, r, io_a, a, b, e);
        reverse(v, p, 16);
        if (memcmp(v, e, 16)) { uint8_t why = 11; smp_send(s, 5, &why, 1); return; }
        reverse(s->ltk, ltk, 16);
        s->have_ltk = true;
        bt_f6(s->mackey, s->nb, s->na, r, io_b, b, a, e);
        smp_send16(s, 13, e);
    } else if (code == 5) {
        s->have_ltk = false;
    }
    (void)len;
}

/* Once encrypted for pairing, the peripheral hands out its keys */
static void distribute(struct sim *s)
{
    if (!s->sc) {
        sim_random(NULL, s->ltk, 16);
        smp_send(s, 6, s->ltk, 16);
        uint8_t id[10] = { 0x34, 0x12, 1, 2, 3, 4, 5, 6, 7, 8 };
        smp_send(s, 7, id, sizeof id);
    }
    sim_random(NULL, s->irk, 16);
    smp_send(s, 8, s->irk, 16);
    uint8_t a[7] = { 1 };
    memcpy(a + 1, dev_addr, 6);
    smp_send(s, 9, a, sizeof a);
}

static const uint8_t keyboard_map[] = {
    0x05,0x01, 0x09,0x06, 0xA1,0x01, 0x85,0x01,
    0x05,0x07, 0x19,0xE0, 0x29,0xE7, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x08, 0x81,0x02,
    0x95,0x01, 0x75,0x08, 0x81,0x01,
    0x95,0x06, 0x75,0x08, 0x15,0x00, 0x25,0x65, 0x05,0x07, 0x19,0x00, 0x29,0x65, 0x81,0x00,
    0xC0 };
static const uint8_t mouse_map[] = {
    0x05,0x01, 0x09,0x02, 0xA1,0x01, 0x85,0x02, 0x09,0x01, 0xA1,0x00,
    0x05,0x09, 0x19,0x01, 0x29,0x03, 0x15,0x00, 0x25,0x01, 0x95,0x03, 0x75,0x01, 0x81,0x02,
    0x95,0x01, 0x75,0x05, 0x81,0x01,
    0x05,0x01, 0x09,0x30, 0x09,0x31, 0x16,0x01,0xF8, 0x26,0xFF,0x07, 0x75,0x0C, 0x95,0x02, 0x81,0x06,
    0x09,0x38, 0x15,0x81, 0x25,0x7F, 0x75,0x08, 0x95,0x01, 0x81,0x06,
    0xC0, 0xC0 };

/* The attribute table: service 0x10..0x1F, report map at 0x13, one input report at 0x15 (CCCD 0x16,
 * report reference 0x17) */
static void att(struct sim *s, const uint8_t *p, size_t len)
{
    const uint8_t *map = s->kind == SIM_MOUSE ? mouse_map : keyboard_map;
    size_t map_len = s->kind == SIM_MOUSE ? sizeof mouse_map : sizeof keyboard_map;
    uint8_t r[23] = { 0x01, p[0], 0, 0, 0x0A };
    uint16_t n = 5, from = len >= 3 ? get16(p + 1) : 0;
    if (!s->encrypted) { r[4] = 0x0F; to_host(s, CID_ATT, r, 5); return; }     /* insufficient encryption */
    if (p[0] == 0x06) {
        uint8_t f[5] = { 0x07, 0x10, 0, 0x1F, 0 };
        memcpy(r, f, n = 5);
    } else if (p[0] == 0x08) {
        /* declaration, properties, value handle, type: a name, the map, the report */
        static const uint8_t chars[3][7] = { { 0x11,0, 0x02, 0x12,0, 0x4A,0x2A }, { 0x14,0, 0x12, 0x15,0, 0x4D,0x2A },
                                             { 0x18,0, 0x02, 0x19,0, 0x4E,0x2A } };
        static const uint8_t map_char[7] = { 0x12,0, 0x02, 0x13,0, 0x4B,0x2A };
        const uint8_t *c = from <= 0x11 ? chars[0] : from <= 0x12 ? map_char : from <= 0x14 ? chars[1]
                           : from <= 0x18 ? chars[2] : NULL;
        if (c) { r[0] = 0x09; r[1] = 7; memcpy(r + 2, c, 7); n = 9; }
    } else if (p[0] == 0x04) {
        if (from <= 0x17) {
            uint8_t f[10] = { 0x05, 1, 0x16,0, 0x02,0x29, 0x17,0, 0x08,0x29 };
            memcpy(r, f, n = 10);
        }
    } else if (p[0] == 0x0A || p[0] == 0x0C) {
        size_t off = p[0] == 0x0C ? get16(p + 3) : 0;
        r[0] = p[0] + 1;
        if (from == 0x17) {
            r[1] = s->kind == SIM_MOUSE ? 2 : 1; r[2] = 1; n = 3;
        } else if (from == 0x13 && off <= map_len) {
            size_t c = map_len - off < 22 ? map_len - off : 22;
            memcpy(r + 1, map + off, c);
            n = (uint16_t)(1 + c);
        }
    } else if (p[0] == 0x12 && from == 0x16) {
        s->subscribed = true;
        r[0] = 0x13; n = 1;
    } else {
        return;
    }
    to_host(s, CID_ATT, r, n);
}

static void acl(struct sim *s, const uint8_t *d, size_t len)
{
    uint8_t done[5] = { 1, (uint8_t)s->handle, (uint8_t)(s->handle >> 8), 1, 0 };
    event(s, 0x13, done, sizeof done);
    if ((get16(d) & 0x3000) != 0x1000) { s->rx_len = 0; s->rx_want = get16(d + 4) + 4; }
    memcpy(s->rx + s->rx_len, d + 4, len - 4);
    s->rx_len += (uint16_t)(len - 4);
    if (s->rx_len < s->rx_want) return;
    uint16_t cid = get16(s->rx + 2);
    if (cid == CID_SMP) pairing(s, s->rx + 4, s->rx_want - 4u);
    else if (cid == CID_ATT) att(s, s->rx + 4, s->rx_want - 4u);
}

static void command(struct sim *s, const uint8_t *d)
{
    uint16_t op = get16(d);
    const uint8_t *p = d + 3;
    if (s->other) {
        if ((op == OP_LE_CREATE_CONN && !memcmp(p + 6, dev_addrs[s->other->kind], 6)) ||
            ((op == OP_DISCONNECT || op == OP_LE_START_ENC) && get16(p) == s->other->handle))
            s = s->other;
        else if (op == OP_LE_READ_P256 || op == OP_LE_DHKEY) {
            if (s->other->connected && !s->other->encrypted) s = s->other;
        }
    }
    uint8_t r[70] = { 0 };
    switch (op) {
    case 0x1002: if (s->sc) r[34] = 0x06; complete(s, op, r, 64); break;
    case 0x1009: complete(s, op, host_addr, 6); break;
    case 0x1001: {                                      /* a BCM20703A1, as in a MacBook: HCI 6 (4.0) */
        static const uint8_t v[8] = { 6, 0x00, 0x10, 6, 0x0f, 0x00, 0x05, 0x21 };
        complete(s, op, v, 8);
        break;
    }
    case 0x0C14: {
        static uint8_t n[248] = "Sim BT";
        complete(s, op, n, sizeof n);
        break;
    }
    case 0x2002: r[0] = 27; r[2] = 4; complete(s, op, r, 3); break;
    case OP_LE_SCAN_ENABLE: s->scanning = p[0]; complete(s, op, NULL, 0); break;
    case OP_LE_CREATE_CONN: {
        status(s, op);
        if (s->out_of_reach) break;
        uint8_t e[19] = { 0x01, 0, (uint8_t)s->handle, (uint8_t)(s->handle >> 8) };
        s->connected = true;
        s->encrypted = false;
        event(s, 0x3E, e, sizeof e);
        break;
    }
    case OP_DISCONNECT: status(s, op); sim_disconnect(s); break;
    case OP_LE_START_ENC: {
        status(s, op);
        bool ok = s->have_ltk && !memcmp(p + 12, s->ltk, 16);
        uint8_t e[4] = { ok ? 0 : 0x06, (uint8_t)s->handle, (uint8_t)(s->handle >> 8), ok };
        bool pairing_now = get16(p + 10) == 0 && s->pairings && !s->encrypted && ok && !s->distributed;
        s->encrypted = ok;
        event(s, 0x08, e, sizeof e);
        if (pairing_now) { s->distributed = true; distribute(s); }
        break;
    }
    case OP_LE_READ_P256: {
        status(s, op);
        uint8_t e[66] = { 0x08, 0 };
        sim_random(NULL, e + 2, 64);
        event(s, 0x3E, e, sizeof e);
        break;
    }
    case OP_LE_DHKEY: {
        status(s, op);
        uint8_t e[34] = { 0x09, 0 };
        sim_random(NULL, e + 2, 32);
        reverse(s->dhkey, e + 2, 32);
        event(s, 0x3E, e, sizeof e);
        break;
    }
    default:
        s->vendor_cmds += op >= 0xFC00;
        s->resets += op == 0x0C03;
        complete(s, op, NULL, 0);
        break;
    }
}

static int sim_send(struct hci_transport *t, uint8_t type, const uint8_t *d, size_t len)
{
    struct sim *s = t->priv;
    if (s->mute) return 0;
    if (type == HCI_PKT_COMMAND) command(s, d);
    else acl(s->other && (get16(d) & 0x0FFF) == s->other->handle ? s->other : s, d, len);
    return 0;
}

static const struct hci_transport_ops sim_ops = { .send = sim_send };

void sim_init(struct sim *s, enum sim_kind kind, bool sc)
{
    memset(s, 0, sizeof *s);
    s->t = (struct hci_transport){ .ops = &sim_ops, .name = "sim", .priv = s };
    s->kind = kind;
    s->sc = sc;
    s->key_size = 16;
    s->main = s;
    s->handle = HANDLE;
}

void sim_add(struct sim *s, struct sim *second, enum sim_kind kind)
{
    sim_init(second, kind, s->sc);
    second->main = s;
    second->handle = HANDLE + 1;
    s->other = second;
}

void sim_pump(struct sim *s)
{
    while (s->qcount) {
        int i = s->qhead;
        uint8_t type = s->q[i].type, d[300];
        uint16_t len = s->q[i].len;
        memcpy(d, s->q[i].data, len);
        s->qhead = (s->qhead + 1) % 64;
        s->qcount--;
        bt_host_rx(s->h, type, d, len);
    }
}

void sim_advertise(struct sim *s)
{
    if (!s->main->scanning) return;
    const char *name = s->kind == SIM_MOUSE ? "Sim Mouse" : "Sim Keys";
    uint8_t p[64] = { 0x02, 1, 0 /* connectable */, 1 /* random */ };
    memcpy(p + 4, dev_addr, 6);
    if (s->private_addr) {
        uint8_t irk[16], prand[3] = { 0x41, 0x02, 0x03 }, hash[3];
        reverse(irk, s->irk, 16);
        bt_ah(irk, prand, hash);
        reverse(p + 4, hash, 3);
        reverse(p + 7, prand, 3);
    }
    size_t n = strlen(name);
    p[10] = (uint8_t)(n + 2);
    p[11] = (uint8_t)(n + 1);
    p[12] = 0x09;
    memcpy(p + 13, name, n);
    p[13 + n] = 0xC4;                               /* RSSI -60 */
    event(s, 0x3E, p, 14 + n);
    sim_pump(s->main);
}

void sim_disconnect(struct sim *s)
{
    uint8_t e[4] = { 0, (uint8_t)s->handle, (uint8_t)(s->handle >> 8), 0x13 };
    s->connected = s->encrypted = false;
    event(s, 0x05, e, sizeof e);
}

void sim_input(struct sim *s, const uint8_t *report, size_t len)
{
    uint8_t p[23] = { 0x1B, 0x15, 0 };
    memcpy(p + 3, report, len);
    to_host(s, CID_ATT, p, (uint16_t)(len + 3));
    sim_pump(s->main);
}
