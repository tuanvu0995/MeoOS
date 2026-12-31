/* See wpa.h. */
#include <string.h>
#include "aes.h"
#include "sha1.h"
#include "wpa.h"

#define HDR         99              /* EAPOL header and the fixed part of the key descriptor */
#define OFF_INFO    5
#define OFF_REPLAY  9
#define OFF_NONCE   17
#define OFF_RSC     65
#define OFF_MIC     81
#define OFF_DLEN    97

#define KI_VERSION  0x0007
#define KI_AES      0x0002          /* HMAC-SHA1 MIC, AES key wrap */
#define KI_PAIRWISE 0x0008
#define KI_INSTALL  0x0040
#define KI_ACK      0x0080
#define KI_MIC      0x0100
#define KI_SECURE   0x0200
#define KI_ERROR    0x0400
#define KI_REQUEST  0x0800
#define KI_ENCRYPTED 0x1000

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static void mic(const uint8_t kck[16], const uint8_t *frame, size_t len, uint8_t out[16])
{
    static const uint8_t zero[16];
    uint8_t d[SHA1_LEN];
    struct sha1_part parts[3] = { { frame, OFF_MIC }, { zero, 16 }, { frame + OFF_MIC + 16, len - OFF_MIC - 16 } };
    hmac_sha1(kck, 16, parts, 3, d);
    memcpy(out, d, 16);
}

static bool mic_ok(const uint8_t kck[16], const uint8_t *frame, size_t len)
{
    uint8_t m[16], diff = 0;
    mic(kck, frame, len, m);
    for (int i = 0; i < 16; i++) diff |= m[i] ^ frame[OFF_MIC + i];
    return !diff;
}

static void derive_ptk(struct wpa *w)
{
    uint8_t d[76], ptk[48];
    bool a_first = memcmp(w->aa, w->spa, 6) < 0, n_first = memcmp(w->anonce, w->snonce, 32) < 0;
    memcpy(d, a_first ? w->aa : w->spa, 6);
    memcpy(d + 6, a_first ? w->spa : w->aa, 6);
    memcpy(d + 12, n_first ? w->anonce : w->snonce, 32);
    memcpy(d + 44, n_first ? w->snonce : w->anonce, 32);
    wpa_prf(w->pmk, "Pairwise key expansion", d, sizeof d, ptk, sizeof ptk);
    memcpy(w->kck, ptk, 16);
    memcpy(w->kek, ptk + 16, 16);
    memcpy(w->tk, ptk + 32, 16);
    memset(ptk, 0, sizeof ptk);
}

/* An EAPOL-Key frame from the station, answering 'req' */
static size_t build(const uint8_t kck[16], const uint8_t *req, uint16_t info, const uint8_t *nonce,
                    const uint8_t *data, size_t data_len, uint8_t *out)
{
    size_t len = HDR + data_len;
    memset(out, 0, len);
    out[0] = req[0];
    out[1] = 3;
    put_be16(out + 2, (uint16_t)(len - 4));
    out[4] = 2;
    put_be16(out + OFF_INFO, info | KI_AES | KI_MIC);
    memcpy(out + OFF_REPLAY, req + OFF_REPLAY, 8);
    if (nonce) memcpy(out + OFF_NONCE, nonce, 32);
    put_be16(out + OFF_DLEN, (uint16_t)data_len);
    if (data_len) memcpy(out + HDR, data, data_len);
    mic(kck, out, len, out + OFF_MIC);
    return len;
}

/* Walk the decrypted key data: the group key, and the access point's RSN element, which must be the beacon's.
 * need_rsn: message 3 of the 4-way handshake carries it, the group key handshake does not. */
static bool key_data(const struct wpa *w, const uint8_t *p, size_t len, bool need_rsn, struct wpa_result *res)
{
    bool have_rsn = false, have_gtk = false;
    for (size_t o = 0; o + 2 <= len && o + 2u + p[o + 1] <= len; o += 2u + p[o + 1]) {
        const uint8_t *e = p + o;
        if (e[0] == 0x30 && !have_rsn) {
            have_rsn = true;
            if (e[1] + 2 != w->ap_rsn_len || memcmp(e, w->ap_rsn, w->ap_rsn_len)) return false;
        } else if (e[0] == 0xDD && e[1] == 6 + 16 && !memcmp(e + 2, "\x00\x0f\xac\x01", 4)) {
            res->gtk_index = e[6] & 3;
            memcpy(res->gtk, e + 8, 16);
            have_gtk = true;
        }
    }
    return have_gtk && (have_rsn || !need_rsn);
}

static void take_group_key(struct wpa *w, const uint8_t *frame, struct wpa_result *res)
{
    if (w->gtk_index_installed == res->gtk_index + 1 && !memcmp(w->installed_gtk, res->gtk, 16)) return;
    w->gtk_index_installed = res->gtk_index + 1;
    memcpy(w->installed_gtk, res->gtk, 16);
    memcpy(res->gtk_rsc, frame + OFF_RSC, 6);
    res->set_group = true;
}

static bool message1(struct wpa *w, const uint8_t *f, uint8_t *reply, struct wpa_result *res)
{
    /* no MIC: anyone can send this, so it changes nothing but the keys of the handshake in progress */
    if (!w->have_ptk || memcmp(w->anonce, f + OFF_NONCE, 32)) {
        memcpy(w->anonce, f + OFF_NONCE, 32);
        w->random(w->arg, w->snonce, 32);
        derive_ptk(w);
        w->have_ptk = true;
    }
    res->reply_len = build(w->kck, f, KI_PAIRWISE, w->snonce, w->own_rsn, w->own_rsn_len, reply);
    return true;
}

/* Message 3 of the 4-way handshake, or message 1 of the group key handshake */
static bool with_keys(struct wpa *w, const uint8_t *f, size_t len, uint16_t info, uint8_t *reply, struct wpa_result *res)
{
    bool pairwise = info & KI_PAIRWISE;
    size_t data_len = be16(f + OFF_DLEN);
    uint8_t data[512];
    /* the group key handshake is protected by the keys that are in use, not by those of an unanswered message 1 */
    const uint8_t *kck = pairwise ? w->kck : w->group_kck, *kek = pairwise ? w->kek : w->group_kek;
    if (!w->have_ptk || !(info & KI_MIC) || !(info & KI_ENCRYPTED) || !mic_ok(kck, f, len)) return false;
    if (pairwise ? memcmp(f + OFF_NONCE, w->anonce, 32) != 0 : !w->complete) return false;
    if (data_len > sizeof data + 8 || !aes128_unwrap(kek, f + HDR, data_len, data)) return false;
    data_len -= 8;
    if (!key_data(w, data, data_len, pairwise, res)) return false;

    memcpy(w->replay, f + OFF_REPLAY, 8);
    w->have_replay = true;
    res->reply_len = build(kck, f, (pairwise ? KI_PAIRWISE : 0) | KI_SECURE, NULL, NULL, 0, reply);
    /* a repeated message 3 is answered again but installs nothing: a reinstalled key would restart its packet
     * numbers (the "KRACK" attacks) */
    if (pairwise && (!w->tk_installed || memcmp(w->installed_tk, w->tk, 16))) {
        memcpy(w->installed_tk, w->tk, 16);
        w->tk_installed = true;
        memcpy(w->group_kck, w->kck, 16);
        memcpy(w->group_kek, w->kek, 16);
        memcpy(res->tk, w->tk, 16);
        res->set_pairwise = true;
        res->done = !w->complete;
        w->complete = true;
    }
    take_group_key(w, f, res);
    memset(data, 0, sizeof data);
    return true;
}

bool wpa_rx(struct wpa *w, const uint8_t *f, size_t len, uint8_t reply[WPA_FRAME_MAX], struct wpa_result *res)
{
    memset(res, 0, sizeof *res);
    if (len < HDR || f[1] != 3 || f[4] != 2) return false;
    size_t whole = 4u + be16(f + 2);
    if (whole < HDR || whole > len || HDR + (size_t)be16(f + OFF_DLEN) > whole) return false;
    uint16_t info = be16(f + OFF_INFO);
    if ((info & KI_VERSION) != KI_AES || !(info & KI_ACK) || (info & (KI_ERROR | KI_REQUEST))) return false;
    if (w->have_replay && memcmp(f + OFF_REPLAY, w->replay, 8) <= 0) return false;
    if ((info & KI_PAIRWISE) && !(info & (KI_MIC | KI_INSTALL))) return message1(w, f, reply, res);
    return with_keys(w, f, whole, info, reply, res);
}
