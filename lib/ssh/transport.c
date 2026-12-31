/* SSH library: transport layer (RFC 4253) for both roles. See include/ssh.h.
 *   key exchange  curve25519-sha256 (RFC 8731), OpenSSH strict KEX required from the peer
 *   host key      ssh-ed25519 (RFC 8709)
 *   cipher        chacha20-poly1305@openssh.com
 * One fixed algorithm set: a peer that lacks any part of it is told so and disconnected. */
#include "kernel.h"
#include "ssh.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

#define POLL_MS 5

static void fail(struct ssh_transport *t) { t->closed = true; }

/* ---- socket I/O ---- */
static bool send_all(struct ssh_transport *t, const uint8_t *p, int n)
{
    while (n > 0) {
        int r = ssh_port_send(t->fd, p, (size_t)n);
        if (r <= 0) { fail(t); return false; }
        p += r; n -= r;
    }
    return true;
}

/* Read up to the wanted number of bytes without waiting. 1 = complete, 0 = not yet, -1 = closed. */
static int fill(struct ssh_transport *t, int want)
{
    while (t->in_have < want) {
        int r = ssh_port_recv(t->fd, t->in + t->in_have, (size_t)(want - t->in_have));
        if (r > 0) { t->in_have += r; continue; }
        return r < 0 ? -1 : 0;
    }
    return 1;
}

/* When does a wait that starts now end? Before login the whole exchange shares one deadline. */
static uint32_t wait_end(const struct ssh_transport *t)
{
    return t->timed ? t->deadline : ssh_port_ms() + (t->wait_ms ? t->wait_ms : 30000);
}
static bool past(uint32_t deadline) { return (int32_t)(ssh_port_ms() - deadline) > 0; }

static void count(struct ssh_transport *t, int n)
{
    t->bytes = t->bytes + (uint32_t)n < t->bytes ? 0xFFFFFFFFu : t->bytes + (uint32_t)n;
}

static void nonce_of(uint32_t seq, uint8_t nonce[8])
{
    memset(nonce, 0, 4);
    nonce[4] = (uint8_t)(seq >> 24); nonce[5] = (uint8_t)(seq >> 16);
    nonce[6] = (uint8_t)(seq >> 8);  nonce[7] = (uint8_t)seq;
}

static bool send_now(struct ssh_transport *t, const uint8_t *payload, int len)
{
    uint8_t *o = t->out, nonce[8], poly_key[32];
    if (t->closed || len < 1 || len > SSH_OUT_MAX) return false;
    if (t->seq_out >= SSH_SEQ_LIMIT) { fail(t); return false; }     /* see SSH_SEQ_LIMIT */
    /* padding makes the encrypted part (or the whole clear packet) a multiple of 8, minimum 4 */
    int unit = 1 + len + (t->enc_out ? 0 : 4);
    int pad = 8 - unit % 8;
    if (pad < 4) pad += 8;
    uint32_t plen = (uint32_t)(1 + len + pad);
    o[0] = (uint8_t)(plen >> 24); o[1] = (uint8_t)(plen >> 16); o[2] = (uint8_t)(plen >> 8); o[3] = (uint8_t)plen;
    o[4] = (uint8_t)pad;
    memmove(o + 5, payload, (size_t)len);
    ssh_port_random(o + 5 + len, (size_t)pad);
    int total = 4 + (int)plen;
    if (t->enc_out) {
        nonce_of(t->seq_out, nonce);
        crypto_chacha20_djb(o, o, 4, t->key_out + 32, nonce, 0);                /* length, header key */
        crypto_chacha20_djb(poly_key, NULL, 32, t->key_out, nonce, 0);
        crypto_chacha20_djb(o + 4, o + 4, plen, t->key_out, nonce, 1);
        crypto_poly1305(o + total, o, (size_t)total, poly_key);
        crypto_wipe(poly_key, sizeof(poly_key));
        total += 16;
    }
    t->seq_out++;
    count(t, len);
    return send_all(t, o, total);
}

/* Key exchange messages (and a disconnect) may go out while an exchange runs; nothing else may (RFC 4253 7.1) */
static bool passes_kex(uint8_t type)
{
    return type == SSH_MSG_DISCONNECT || (type >= 20 && type <= 49);
}

bool ssh_send(struct ssh_transport *t, const uint8_t *payload, int len)
{
    if (t->closed || len < 1 || len > SSH_OUT_MAX) return false;
    if (t->kex_sent && !passes_kex(payload[0])) {
        if (len > 255 || t->held_len + 1 + len > (int)sizeof(t->held)) { fail(t); return false; }
        t->held[t->held_len++] = (uint8_t)len;
        memcpy(t->held + t->held_len, payload, (size_t)len);
        t->held_len += len;
        return true;
    }
    return send_now(t, payload, len);
}

/* Receive one packet. 1 = payload ready, 0 = nothing yet (only when !wait), -1 = error or closed. */
static int recv_raw(struct ssh_transport *t, bool wait)
{
    uint8_t nonce[8], poly_key[32], mac[16];
    uint32_t deadline = wait_end(t);
    for (;;) {
        int r;
        if (!t->in_len_known) {
            r = fill(t, 4);
            if (r > 0) {
                uint8_t len[4];
                memcpy(len, t->in, 4);
                if (t->enc_in) {
                    nonce_of(t->seq_in, nonce);
                    crypto_chacha20_djb(len, len, 4, t->key_in + 32, nonce, 0);
                }
                uint32_t plen = (uint32_t)len[0] << 24 | (uint32_t)len[1] << 16 | (uint32_t)len[2] << 8 | len[3];
                if (t->seq_in >= SSH_SEQ_LIMIT) return -1;
                /* RFC 4253: the packet (length field included unless it is encrypted separately) is a multiple of 8 */
                if (plen < 8 || plen > SSH_IN_MAX || (plen + (t->enc_in ? 0 : 4)) % 8) return -1;
                t->in_need = 4 + (int)plen + (t->enc_in ? 16 : 0);
                t->in_len_known = true;
            }
        }
        if (t->in_len_known) {
            r = fill(t, t->in_need);
            if (r > 0) break;
        }
        if (r < 0) return -1;
        if (!wait) return 0;
        if (past(deadline)) return -1;
        ssh_port_sleep(POLL_MS);
    }
    int body = t->in_need - 4 - (t->enc_in ? 16 : 0);
    if (t->enc_in) {
        nonce_of(t->seq_in, nonce);
        crypto_chacha20_djb(poly_key, NULL, 32, t->key_in, nonce, 0);
        crypto_poly1305(mac, t->in, (size_t)(4 + body), poly_key);
        crypto_wipe(poly_key, sizeof(poly_key));
        if (crypto_verify16(mac, t->in + 4 + body)) return -1;
        crypto_chacha20_djb(t->in + 4, t->in + 4, (size_t)body, t->key_in, nonce, 1);
    }
    t->seq_in++;
    int pad = t->in[4];
    t->payload = t->in + 5;
    t->payload_len = body - 1 - pad;
    t->in_have = 0;
    t->in_len_known = false;
    if (pad < 4 || t->payload_len < 1) return -1;
    count(t, t->payload_len);
    return 1;
}

void ssh_disconnect(struct ssh_transport *t, uint32_t reason, const char *text)
{
    uint8_t m[128];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    ssh_put_u8(&b, SSH_MSG_DISCONNECT);
    ssh_put_u32(&b, reason);
    ssh_put_cstring(&b, text);
    ssh_put_cstring(&b, "");
    if (!b.overflow) send_now(t, m, b.len);
    fail(t);
}

void ssh_wipe(struct ssh_transport *t)
{
    crypto_wipe(t->key_in, sizeof(t->key_in));
    crypto_wipe(t->key_out, sizeof(t->key_out));
    crypto_wipe(t->in, sizeof(t->in));          /* the last packets in the clear: possibly a password */
    crypto_wipe(t->out, sizeof(t->out));
    crypto_wipe(t->held, sizeof(t->held));
    t->closed = true;
}

/* ---- key exchange ---- */
static void hash_string(struct sha256 *h, const void *data, int n)
{
    uint8_t len[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
    sha256_update(h, len, 4);
    sha256_update(h, data, (size_t)n);
}

/* 64 bytes of key material: HASH(K || H || letter || session_id), extended once */
static void derive(const uint8_t *k_mpint, int klen, const uint8_t *H, char letter, const uint8_t *sid, uint8_t out[64])
{
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h, k_mpint, (size_t)klen);
    sha256_update(&h, H, 32);
    sha256_update(&h, &letter, 1);
    sha256_update(&h, sid, 32);
    sha256_final(&h, out);
    sha256_init(&h);
    sha256_update(&h, k_mpint, (size_t)klen);
    sha256_update(&h, H, 32);
    sha256_update(&h, out, 32);
    sha256_final(&h, out + 32);
    crypto_wipe(&h, sizeof(h));
}

static bool read_version(struct ssh_transport *t, char *line, int max)
{
    uint32_t deadline = wait_end(t);
    int total = 0;
    for (int tries = 0; tries < 8; tries++) {       /* a few other lines may come before the version */
        int len = 0;
        for (;;) {
            char c;
            /* checked for every byte: a peer that never pauses must not keep the loop (and the CPU) busy */
            if (past(deadline) || total > 2048) return false;
            int r = ssh_port_recv(t->fd, &c, 1);
            if (r < 0) return false;
            if (r == 0) {
                ssh_port_sleep(POLL_MS);
                continue;
            }
            total++;
            if (c == '\n') break;
            if (len < max - 1) line[len++] = c;
        }
        if (len && line[len - 1] == '\r') len--;
        line[len] = 0;
        if (!strncmp(line, "SSH-2.0-", 8) || !strncmp(line, "SSH-1.99-", 9)) return true;
    }
    return false;
}

static bool send_kexinit(struct ssh_transport *t)
{
    uint8_t cookie[16];
    struct ssh_buf b = { t->my_kexinit, 0, sizeof(t->my_kexinit), false };
    ssh_put_u8(&b, SSH_MSG_KEXINIT);
    ssh_port_random(cookie, sizeof(cookie));
    ssh_put(&b, cookie, sizeof(cookie));
    ssh_put_cstring(&b, t->role == SSH_SERVER
                    ? "curve25519-sha256,curve25519-sha256@libssh.org,kex-strict-s-v00@openssh.com"
                    : "curve25519-sha256,curve25519-sha256@libssh.org,kex-strict-c-v00@openssh.com");
    ssh_put_cstring(&b, "ssh-ed25519");
    ssh_put_cstring(&b, "chacha20-poly1305@openssh.com");
    ssh_put_cstring(&b, "chacha20-poly1305@openssh.com");
    ssh_put_cstring(&b, "hmac-sha2-256");           /* never used: the cipher brings its own MAC */
    ssh_put_cstring(&b, "hmac-sha2-256");
    ssh_put_cstring(&b, "none");
    ssh_put_cstring(&b, "none");
    ssh_put_cstring(&b, "");
    ssh_put_cstring(&b, "");
    ssh_put_u8(&b, 0);
    ssh_put_u32(&b, 0);
    if (b.overflow) return false;
    t->my_kexinit_len = b.len;
    t->kex_sent = true;                             /* before sending: from here on other packets are held back */
    return send_now(t, t->my_kexinit, b.len);
}

/* The next key exchange message. During the first exchange nothing else may arrive (strict KEX);
 * later ones may be interleaved with messages that carry nothing. */
static bool kex_recv(struct ssh_transport *t, uint8_t type)
{
    for (;;) {
        if (recv_raw(t, true) <= 0) return false;
        if (t->payload[0] == type) return true;
        if (!t->established || (t->payload[0] != SSH_MSG_IGNORE && t->payload[0] != SSH_MSG_DEBUG)) return false;
    }
}

/* One key exchange. The peer's KEXINIT is the current packet; ours is sent here unless it is out already. */
static bool kex(struct ssh_transport *t)
{
    uint8_t eph_sk[32], q_c[32], q_s[32], shared[32], H[32], sig[64], hk[32], k_mpint[4 + 33];
    uint8_t ks[SSH_KEY_BLOB_LEN], m[200];
    bool server = t->role == SSH_SERVER, first = !t->established, ok = false;
    struct sha256 h;
    struct ssh_buf b;
    int n;

    struct ssh_reader r = { t->payload + 17, t->payload_len - 17, t->payload_len < 17 };
    const uint8_t *kexl = ssh_get_string(&r, &n);
    bool has_kex = ssh_namelist_has(kexl, n, "curve25519-sha256") || ssh_namelist_has(kexl, n, "curve25519-sha256@libssh.org");
    if (first) t->strict = ssh_namelist_has(kexl, n, server ? "kex-strict-c-v00@openssh.com" : "kex-strict-s-v00@openssh.com");
    const uint8_t *hkl = ssh_get_string(&r, &n);
    bool has_hk = ssh_namelist_has(hkl, n, "ssh-ed25519");
    const uint8_t *c1 = ssh_get_string(&r, &n);
    bool has_c1 = ssh_namelist_has(c1, n, "chacha20-poly1305@openssh.com");
    const uint8_t *c2 = ssh_get_string(&r, &n);
    bool has_c2 = ssh_namelist_has(c2, n, "chacha20-poly1305@openssh.com");
    bool usable = !r.bad && has_kex && has_hk && has_c1 && has_c2;

    /* the exchange hash wants the client's KEXINIT first; the peer's is only in the buffer until the next packet */
    h = t->vhash;
    if (server) hash_string(&h, t->payload, t->payload_len);
    if (!t->kex_sent && !send_kexinit(t)) goto out;
    hash_string(&h, t->my_kexinit, t->my_kexinit_len);
    if (!server) hash_string(&h, t->payload, t->payload_len);

    if (!t->strict) {
        /* without strict KEX an attacker on the path can delete packets right after NEWKEYS (Terrapin, CVE-2023-48795) */
        ssh_disconnect(t, 3, server ? "strict key exchange (kex-strict-c-v00@openssh.com) is required; update your SSH client"
                                    : "strict key exchange (kex-strict-s-v00@openssh.com) is required");
        goto out;
    }
    if (!usable) {
        ssh_disconnect(t, 3, "no common algorithms (need curve25519-sha256, ssh-ed25519, chacha20-poly1305@openssh.com)");
        goto out;
    }

    ssh_port_random(eph_sk, 32);
    if (server) {
        if (!kex_recv(t, SSH_MSG_KEX_ECDH_INIT)) goto out;
        r = (struct ssh_reader){ t->payload + 1, t->payload_len - 1, false };
        const uint8_t *qc = ssh_get_string(&r, &n);
        if (r.bad || n != 32) goto out;
        memcpy(q_c, qc, 32);
        crypto_x25519_public_key(q_s, eph_sk);
        crypto_x25519(shared, eph_sk, q_c);
        memcpy(hk, t->host_pk, 32);
    } else {
        int klen, slen;
        crypto_x25519_public_key(q_c, eph_sk);
        b = (struct ssh_buf){ m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_KEX_ECDH_INIT);
        ssh_put_string(&b, q_c, 32);
        if (!send_now(t, m, b.len) || !kex_recv(t, SSH_MSG_KEX_ECDH_REPLY)) goto out;
        r = (struct ssh_reader){ t->payload + 1, t->payload_len - 1, false };
        const uint8_t *kblob = ssh_get_string(&r, &klen);
        const uint8_t *qs = ssh_get_string(&r, &n);
        const uint8_t *sblob = ssh_get_string(&r, &slen);
        if (r.bad || n != 32) goto out;
        const uint8_t *key = ssh_key_from_blob(kblob, klen, 32), *s = ssh_key_from_blob(sblob, slen, 64);
        if (!key || !s) goto out;
        memcpy(hk, key, 32);
        memcpy(q_s, qs, 32);
        memcpy(sig, s, 64);
        /* later exchanges must be with the host that the first one was made with */
        if (!first && crypto_verify32(hk, t->host_pk)) goto out;
        crypto_x25519(shared, eph_sk, q_s);
    }
    crypto_wipe(eph_sk, 32);
    uint8_t nonzero = 0;
    for (int i = 0; i < 32; i++) nonzero |= shared[i];
    if (!nonzero) goto out;

    /* K as an mpint: big-endian, no leading zero bytes, a 0x00 in front if the top bit is set */
    int skip = 0;
    while (skip < 31 && !shared[skip]) skip++;
    int klen = 32 - skip, lead = (shared[skip] & 0x80) ? 1 : 0;
    struct ssh_buf kb = { k_mpint, 0, sizeof(k_mpint), false };
    ssh_put_u32(&kb, (uint32_t)(klen + lead));
    if (lead) ssh_put_u8(&kb, 0);
    ssh_put(&kb, shared + skip, klen);
    crypto_wipe(shared, 32);

    ssh_key_blob(hk, ks);
    hash_string(&h, ks, sizeof(ks));
    hash_string(&h, q_c, 32);
    hash_string(&h, q_s, 32);
    sha256_update(&h, k_mpint, (size_t)kb.len);
    sha256_final(&h, H);
    if (first) memcpy(t->session_id, H, 32);

    if (server) {
        crypto_ed25519_sign(sig, t->host_sk, H, 32);
        b = (struct ssh_buf){ m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_KEX_ECDH_REPLY);
        ssh_put_string(&b, ks, sizeof(ks));
        ssh_put_string(&b, q_s, 32);
        ssh_put_u32(&b, 4 + 11 + 4 + 64);
        ssh_put_cstring(&b, "ssh-ed25519");
        ssh_put_string(&b, sig, 64);
        if (b.overflow || !send_now(t, m, b.len)) goto out;
    } else {
        /* the server must prove that it holds the key before anybody is asked whether the key is the right one */
        if (crypto_ed25519_check(sig, hk, H, 32)) goto out;
        if (first) {
            memcpy(t->host_pk, hk, 32);
            if (t->host_key_check && t->host_key_check(t->ctx, hk)) {
                ssh_disconnect(t, 9, "host key not accepted");
                goto out;
            }
        }
    }

    uint8_t newkeys = SSH_MSG_NEWKEYS;
    if (!send_now(t, &newkeys, 1)) goto out;
    derive(k_mpint, kb.len, H, server ? 'D' : 'C', t->session_id, t->key_out);
    t->enc_out = true;
    t->seq_out = 0;                 /* strict KEX: at every NEWKEYS */

    if (!kex_recv(t, SSH_MSG_NEWKEYS)) goto out;
    derive(k_mpint, kb.len, H, server ? 'C' : 'D', t->session_id, t->key_in);
    t->enc_in = true;
    t->seq_in = 0;

    if (!first) t->rekeys++;
    t->established = true;
    t->kex_sent = false;
    t->bytes = 0;
    t->kex_at = ssh_port_ms();
    ok = true;
    /* what had to wait for the new keys */
    for (int i = 0; ok && i < t->held_len; i += 1 + t->held[i]) ok = send_now(t, t->held + i + 1, t->held[i]);
    t->held_len = 0;
out:
    crypto_wipe(eph_sk, sizeof(eph_sk));
    crypto_wipe(shared, sizeof(shared));
    crypto_wipe(k_mpint, sizeof(k_mpint));
    crypto_wipe(H, sizeof(H));
    if (!ok) fail(t);
    return ok;
}

bool ssh_handshake(struct ssh_transport *t)
{
    char peer[256];
    int vlen = t->version ? (int)strlen(t->version) : 0;
    if (vlen < 8 || vlen > 200) { fail(t); return false; }
    memcpy(t->out, t->version, (size_t)vlen);
    memcpy(t->out + vlen, "\r\n", 2);
    if (!send_all(t, t->out, vlen + 2) || !read_version(t, peer, sizeof(peer))) { fail(t); return false; }

    sha256_init(&t->vhash);                         /* V_C, then V_S */
    if (t->role == SSH_SERVER) hash_string(&t->vhash, peer, (int)strlen(peer));
    hash_string(&t->vhash, t->version, vlen);
    if (t->role != SSH_SERVER) hash_string(&t->vhash, peer, (int)strlen(peer));

    if (!send_kexinit(t) || recv_raw(t, true) <= 0 || t->payload[0] != SSH_MSG_KEXINIT) { fail(t); return false; }
    return kex(t);
}

int ssh_recv(struct ssh_transport *t, bool wait)
{
    for (;;) {
        if (t->closed) return -1;
        if (t->allow_rekey && t->established && !t->kex_sent &&
            (t->bytes >= (t->rekey_bytes ? t->rekey_bytes : SSH_REKEY_BYTES) ||
             ssh_port_ms() - t->kex_at >= (t->rekey_ms ? t->rekey_ms : SSH_REKEY_MS))) {
            if (!send_kexinit(t)) { fail(t); return -1; }
        }
        int r = recv_raw(t, wait);
        if (r < 0) fail(t);
        if (r <= 0) return r;
        if (t->allow_rekey && t->payload[0] == SSH_MSG_KEXINIT) {
            if (!kex(t)) return -1;
            if (!wait) return 0;
            continue;
        }
        return 1;
    }
}
