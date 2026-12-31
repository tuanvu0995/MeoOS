/* The Security Manager, initiator side: LE Secure Connections where the controller can do the elliptic-curve
 * work, LE legacy pairing otherwise, with "just works" (mice) or a passkey shown here and typed on the other
 * device (keyboards). The specification's IO capability is "display only".
 *
 * Wire values are least significant byte first; crypto.h wants the opposite, so they are reversed on the way
 * in and out. Secrets live in struct smp and are wiped with the link. */
#include "bt_int.h"
#include "crypto.h"

enum { SMP_IDLE, SMP_RESPONSE, SMP_LOCAL_PK, SMP_PEER_PK, SMP_CONFIRM, SMP_RANDOM, SMP_CHECK, SMP_ENCRYPT, SMP_KEYS };
enum { PDU_PAIRING_REQ = 1, PDU_PAIRING_RSP, PDU_CONFIRM, PDU_RANDOM, PDU_FAILED, PDU_ENC_INFO, PDU_CENTRAL_ID,
       PDU_ID_INFO, PDU_ID_ADDR, PDU_SIGN_INFO, PDU_SECURITY_REQ, PDU_PUBLIC_KEY, PDU_DHKEY_CHECK };
enum { IO_DISPLAY_ONLY = 0, IO_KEYBOARD_ONLY = 2, IO_KEYBOARD_DISPLAY = 4 };
#define AUTH_BONDING  0x01
#define AUTH_MITM     0x04
#define AUTH_SC       0x08
#define KEY_ENC       0x01
#define KEY_ID        0x02
#define WANT_LTK      1
#define WANT_RAND     2
#define WANT_IRK      4
#define WANT_ADDR     8

static void send(struct bt_link *l, uint8_t code, const void *data, uint16_t len)
{
    uint8_t p[65];
    p[0] = code;
    memcpy(p + 1, data, len);
    l->smp.deadline = l->h->now + SMP_TIMEOUT_MS;
    hci_acl_send(l, CID_SMP, p, len + 1);
}

static void send_reversed(struct bt_link *l, uint8_t code, const uint8_t msb[16])
{
    uint8_t le[16];
    reverse(le, msb, 16);
    send(l, code, le, 16);
}

static void addr7(uint8_t out[7], const struct bt_addr *a)
{
    out[0] = a->type;
    reverse(out + 1, a->b, 6);
}

void smp_fail(struct bt_link *l, uint8_t reason)
{
    if (!l->smp.state) return;
    send(l, PDU_FAILED, &reason, 1);
    memset(&l->smp, 0, sizeof l->smp);
    bt_emit(l->h, &(struct bt_event){ .type = BT_EV_PAIR_FAILED, .addr = l->identity, .reason = reason });
    gap_drop_link(l, reason);
}

void smp_start(struct bt_link *l)
{
    struct smp *s = &l->smp;
    uint8_t auth = AUTH_BONDING | AUTH_MITM | (l->h->has_p256 ? AUTH_SC : 0);
    uint8_t req[7] = { PDU_PAIRING_REQ, IO_DISPLAY_ONLY, 0, auth, 16, 0, KEY_ENC | KEY_ID };
    memcpy(s->preq, req, 7);
    s->state = SMP_RESPONSE;
    send(l, PDU_PAIRING_REQ, req + 1, 6);
}

/* The passkey as the 128-bit value the functions take */
static void passkey_value(const struct smp *s, uint8_t out[16])
{
    memset(out, 0, 16);
    if (!s->mitm) return;
    out[13] = (uint8_t)(s->passkey >> 16);
    out[14] = (uint8_t)(s->passkey >> 8);
    out[15] = (uint8_t)s->passkey;
}

static void make_passkey(struct bt_link *l)
{
    uint32_t v;
    uint8_t r[3];
    do {                            /* uniform over 000000..999999 */
        l->h->cfg.random(l->h->cfg.arg, r, sizeof r);
        v = (r[0] | r[1] << 8 | (uint32_t)r[2] << 16) & 0xFFFFF;
    } while (v > 999999);
    l->smp.passkey = v;
    bt_emit(l->h, &(struct bt_event){ .type = BT_EV_PASSKEY, .addr = l->identity, .passkey = v });
}

static void legacy_confirm(struct bt_link *l, const uint8_t random[16], uint8_t out[16])
{
    struct smp *s = &l->smp;
    uint8_t tk[16], preq[7], pres[7], ia[6], ra[6];
    passkey_value(s, tk);
    reverse(preq, s->preq, 7);
    reverse(pres, s->pres, 7);
    reverse(ia, l->h->own.b, 6);
    reverse(ra, l->addr.b, 6);
    bt_c1(tk, random, preq, pres, l->h->own.type, ia, l->addr.type, ra, out);
}

static void sc_confirm(struct bt_link *l, bool local, const uint8_t random[16], uint8_t out[16])
{
    struct smp *s = &l->smp;
    uint8_t ax[32], bx[32];
    reverse(ax, l->h->own_pk, 32);
    reverse(bx, s->peer_pk, 32);
    uint8_t z = s->mitm ? (uint8_t)(0x80 | ((s->passkey >> s->bit) & 1)) : 0;
    if (local) bt_f4(ax, bx, random, z, out);
    else bt_f4(bx, ax, random, z, out);
}

/* A new random number, and our commitment to it where we send one first */
static void next_round(struct bt_link *l)
{
    struct smp *s = &l->smp;
    uint8_t confirm[16];
    l->h->cfg.random(l->h->cfg.arg, s->local_random, 16);
    s->state = SMP_CONFIRM;
    if (s->sc && !s->mitm) return;          /* just works: only the peer commits */
    if (s->sc) sc_confirm(l, true, s->local_random, confirm);
    else legacy_confirm(l, s->local_random, confirm);
    send_reversed(l, PDU_CONFIRM, confirm);
}

static void encrypt(struct bt_link *l, const uint8_t ltk_le[16])
{
    uint8_t p[28] = { 0 };          /* random number and diversifier are zero while pairing */
    put16(p, l->handle);
    memcpy(p + 12, ltk_le, 16);
    l->smp.state = SMP_ENCRYPT;
    l->smp.deadline = l->h->now + SMP_TIMEOUT_MS;
    hci_cmd(l->h, OP_LE_START_ENC, p, sizeof p);
}

/* Secure Connections, authentication stage 2: derive the keys and prove them to each other */
static void send_check(struct bt_link *l)
{
    struct smp *s = &l->smp;
    uint8_t a[7], b[7], ltk[16], r[16], e[16];
    uint8_t iocap[3] = { s->preq[3], s->preq[2], s->preq[1] };
    addr7(a, &l->h->own);
    addr7(b, &l->addr);
    bt_f5(s->dhkey, s->local_random, s->peer_random, a, b, s->mackey, ltk);
    reverse(s->bond.ltk, ltk, 16);
    passkey_value(s, r);
    bt_f6(s->mackey, s->local_random, s->peer_random, r, iocap, a, b, e);
    s->state = SMP_CHECK;
    send_reversed(l, PDU_DHKEY_CHECK, e);
}

static void peer_check(struct bt_link *l)
{
    struct smp *s = &l->smp;
    uint8_t a[7], b[7], r[16], e[16];
    uint8_t iocap[3] = { s->pres[3], s->pres[2], s->pres[1] };
    addr7(a, &l->h->own);
    addr7(b, &l->addr);
    passkey_value(s, r);
    bt_f6(s->mackey, s->peer_random, s->local_random, r, iocap, b, a, e);
    if (!bt_equal(e, s->peer_check, 16)) { smp_fail(l, 0x0B); return; }
    encrypt(l, s->bond.ltk);
}

static void response(struct bt_link *l, const uint8_t *p)
{
    struct smp *s = &l->smp;
    s->pres[0] = PDU_PAIRING_RSP;
    memcpy(s->pres + 1, p, 6);
    uint8_t io = p[0], auth = p[2], key_size = p[3], dist = p[5];
    if (io > IO_KEYBOARD_DISPLAY || p[1]) { smp_fail(l, 0x0A); return; }
    if (key_size != 16) { smp_fail(l, 0x06); return; }          /* shorter keys can be searched */
    s->sc = l->h->has_p256 && (auth & AUTH_SC);
    s->mitm = io == IO_KEYBOARD_ONLY || io == IO_KEYBOARD_DISPLAY;
    s->want_keys = (dist & KEY_ID ? WANT_IRK | WANT_ADDR : 0) | (!s->sc && (dist & KEY_ENC) ? WANT_LTK | WANT_RAND : 0);
    s->bond.addr = l->addr;
    s->bond.flags = (s->sc ? BT_BOND_SC : 0) | (s->mitm ? BT_BOND_MITM : 0);
    if (s->mitm) {
        make_passkey(l);
        if (l->state != LINK_SECURING) return;      /* the listener gave up */
    }
    if (s->sc) {
        s->state = SMP_LOCAL_PK;
        hci_cmd(l->h, OP_LE_READ_P256, NULL, 0);
    } else {
        next_round(l);
    }
}

void smp_local_pk(struct bt_link *l)
{
    struct smp *s = &l->smp;
    if (s->state != SMP_LOCAL_PK) return;
    s->state = SMP_PEER_PK;
    send(l, PDU_PUBLIC_KEY, l->h->own_pk, 64);
}

void smp_dhkey(struct bt_link *l, const uint8_t *key_le)
{
    struct smp *s = &l->smp;
    if (!s->state || !s->sc || s->got_dhkey) return;
    reverse(s->dhkey, key_le, 32);
    s->got_dhkey = true;
    if (s->peer_check_pending) { s->peer_check_pending = false; send_check(l); }
}

static void peer_random(struct bt_link *l, const uint8_t *p)
{
    struct smp *s = &l->smp;
    uint8_t confirm[16];
    reverse(s->peer_random, p, 16);
    if (s->sc) sc_confirm(l, false, s->peer_random, confirm);
    else legacy_confirm(l, s->peer_random, confirm);
    if (!bt_equal(confirm, s->peer_confirm, 16)) { smp_fail(l, 0x04); return; }
    if (s->sc) {
        if (s->mitm && ++s->bit < 20) { next_round(l); return; }
        s->state = SMP_CHECK;
        if (s->got_dhkey) send_check(l);
        else s->peer_check_pending = true;
    } else {
        uint8_t tk[16], stk[16], le[16];
        passkey_value(s, tk);
        bt_s1(tk, s->peer_random, s->local_random, stk);
        reverse(le, stk, 16);
        encrypt(l, le);
    }
}

/* All keys are here: report the bond and go on with the services */
static void keys_done(struct bt_link *l)
{
    struct bt_bond b = l->smp.bond;
    bool keep = l->smp.sc || (b.ediv || b.rand[0] || b.rand[1] || b.rand[2] || b.rand[3] || b.rand[4] ||
                              b.rand[5] || b.rand[6] || b.rand[7]);
    memset(&l->smp, 0, sizeof l->smp);
    l->identity = b.addr;
    l->authenticated = b.flags & BT_BOND_MITM;
    if (keep) {                     /* without a long-term key there is nothing to reconnect with */
        bt_bond_add(l->h, &b);
        bt_emit(l->h, &(struct bt_event){ .type = BT_EV_BONDED, .addr = b.addr, .bond = &b });
    }
    if (l->state == LINK_SECURING) gap_secured(l);
}

void smp_encrypted(struct bt_link *l, bool ok)
{
    if (l->smp.state == SMP_ENCRYPT) {
        if (!ok) { smp_fail(l, 0x08); return; }
        l->encrypted = true;
        l->smp.state = SMP_KEYS;
        l->smp.deadline = l->h->now + SMP_TIMEOUT_MS;
        if (!l->smp.want_keys) keys_done(l);
    } else if (!l->smp.state && l->state == LINK_SECURING) {     /* reconnecting with a bond */
        if (ok) gap_secured(l);
        else gap_drop_link(l, 0x05);    /* never pair again on its own: the user removes the device first */
    } else if (!ok) {
        gap_drop_link(l, 0x05);         /* the link lost its encryption */
    }
}

static void key(struct bt_link *l, uint8_t code, const uint8_t *p)
{
    struct smp *s = &l->smp;
    if (code == PDU_ENC_INFO && (s->want_keys & WANT_LTK)) {
        memcpy(s->bond.ltk, p, 16);
        s->want_keys &= (uint8_t)~WANT_LTK;
    } else if (code == PDU_CENTRAL_ID && (s->want_keys & WANT_RAND)) {
        s->bond.ediv = get16(p);
        memcpy(s->bond.rand, p + 2, 8);
        s->want_keys &= (uint8_t)~WANT_RAND;
    } else if (code == PDU_ID_INFO && (s->want_keys & WANT_IRK)) {
        memcpy(s->bond.irk, p, 16);
        s->want_keys &= (uint8_t)~WANT_IRK;
    } else if (code == PDU_ID_ADDR && (s->want_keys & WANT_ADDR)) {
        static const uint8_t zero[16];
        if (memcmp(s->bond.irk, zero, 16)) {        /* a zero IRK means: no private addresses */
            s->bond.flags |= BT_BOND_HAS_IRK;
            s->bond.addr.type = p[0] & 1;
            memcpy(s->bond.addr.b, p + 1, 6);
        }
        s->want_keys &= (uint8_t)~WANT_ADDR;
    } else {
        return;
    }
    s->deadline = l->h->now + SMP_TIMEOUT_MS;
    if (!s->want_keys) keys_done(l);
}

void smp_rx(struct bt_link *l, const uint8_t *p, size_t len)
{
    /* length of each PDU including the code */
    static const uint8_t size[] = { 0, 7, 7, 17, 17, 2, 17, 11, 17, 8, 17, 2, 65, 17 };
    struct smp *s = &l->smp;
    if (!len || p[0] >= sizeof size || len != size[p[0]] || !s->state) return;
    uint8_t code = *p++;
    if (code == PDU_FAILED) {
        uint8_t reason = *p;
        memset(s, 0, sizeof *s);
        bt_emit(l->h, &(struct bt_event){ .type = BT_EV_PAIR_FAILED, .addr = l->identity, .reason = reason });
        gap_drop_link(l, reason);
    } else if (code == PDU_SECURITY_REQ) {
        return;                     /* we are already pairing */
    } else if (code == PDU_PAIRING_RSP && s->state == SMP_RESPONSE) {
        response(l, p);
    } else if (code == PDU_PUBLIC_KEY && s->state == SMP_PEER_PK) {
        if (!memcmp(p, l->h->own_pk, 32)) { smp_fail(l, 0x0A); return; }   /* our own key played back */
        memcpy(s->peer_pk, p, 64);
        hci_cmd(l->h, OP_LE_DHKEY, p, 64);
        next_round(l);
    } else if (code == PDU_CONFIRM && s->state == SMP_CONFIRM) {
        reverse(s->peer_confirm, p, 16);
        s->state = SMP_RANDOM;
        send_reversed(l, PDU_RANDOM, s->local_random);
    } else if (code == PDU_RANDOM && s->state == SMP_RANDOM) {
        peer_random(l, p);
    } else if (code == PDU_DHKEY_CHECK && s->state == SMP_CHECK && !s->peer_check_pending) {
        reverse(s->peer_check, p, 16);
        peer_check(l);
    } else if (s->state == SMP_KEYS) {
        key(l, code, p);
    } else {
        smp_fail(l, 0x08);          /* out of order */
    }
}
