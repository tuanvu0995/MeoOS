/* See sha1.h. Checked against the published vectors in tests/host/wifi_test.c. */
#include <string.h>
#include "sha1.h"

struct sha1 { uint32_t h[5]; uint64_t len; uint8_t block[64]; };

static uint32_t rol(uint32_t x, int n) { return x << n | x >> (32 - n); }

static void compress(struct sha1 *s)
{
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)s->block[4 * i] << 24 | (uint32_t)s->block[4 * i + 1] << 16 |
               (uint32_t)s->block[4 * i + 2] << 8 | s->block[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 || i >= 60 ? b ^ c ^ d : (b & c) | (b & d) | (c & d);
        uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
        uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void init(struct sha1 *s)
{
    *s = (struct sha1){ .h = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 } };
}

static void update(struct sha1 *s, const void *p, size_t len)
{
    const uint8_t *in = p;
    while (len--) {
        s->block[s->len++ % 64] = *in++;
        if (s->len % 64 == 0) compress(s);
    }
}

static void final(struct sha1 *s, uint8_t out[SHA1_LEN])
{
    uint64_t bits = s->len * 8;
    uint8_t b = 0x80;
    update(s, &b, 1);
    for (b = 0; s->len % 64 != 56; ) update(s, &b, 1);
    for (int i = 7; i >= 0; i--) { b = (uint8_t)(bits >> (8 * i)); update(s, &b, 1); }
    for (int i = 0; i < SHA1_LEN; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

/* The two states after the key blocks, so that PBKDF2 does not hash the key 8192 times */
struct hmac { struct sha1 inner, outer; };

static void hmac_key(struct hmac *h, const uint8_t *key, size_t len)
{
    uint8_t k[64] = { 0 }, pad[64];
    if (len > 64) { struct sha1 s; init(&s); update(&s, key, len); final(&s, k); }
    else memcpy(k, key, len);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    init(&h->inner);
    update(&h->inner, pad, 64);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5C;
    init(&h->outer);
    update(&h->outer, pad, 64);
}

static void hmac_run(const struct hmac *h, const struct sha1_part *parts, int nparts, uint8_t out[SHA1_LEN])
{
    struct sha1 s = h->inner;
    for (int i = 0; i < nparts; i++) update(&s, parts[i].p, parts[i].len);
    final(&s, out);
    s = h->outer;
    update(&s, out, SHA1_LEN);
    final(&s, out);
}

void hmac_sha1(const uint8_t *key, size_t key_len, const struct sha1_part *parts, int nparts, uint8_t out[SHA1_LEN])
{
    struct hmac h;
    hmac_key(&h, key, key_len);
    hmac_run(&h, parts, nparts, out);
}

void wpa_prf(const uint8_t key[32], const char *label, const uint8_t *data, size_t data_len, uint8_t *out, size_t out_len)
{
    struct hmac h;
    hmac_key(&h, key, 32);
    for (uint8_t i = 0; out_len; i++) {
        uint8_t d[SHA1_LEN];
        struct sha1_part parts[3] = { { label, strlen(label) + 1 }, { data, data_len }, { &i, 1 } };
        hmac_run(&h, parts, 3, d);
        size_t n = out_len < SHA1_LEN ? out_len : SHA1_LEN;
        memcpy(out, d, n);
        out += n;
        out_len -= n;
    }
}

void wpa_passphrase_to_pmk(const char *pass, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32])
{
    struct hmac h;
    hmac_key(&h, (const uint8_t *)pass, strlen(pass));
    for (uint8_t block = 1; block <= 2; block++) {
        uint8_t u[SHA1_LEN], t[SHA1_LEN], count[4] = { 0, 0, 0, block };
        struct sha1_part parts[2] = { { ssid, ssid_len }, { count, 4 } };
        hmac_run(&h, parts, 2, u);
        memcpy(t, u, SHA1_LEN);
        for (int r = 1; r < 4096; r++) {
            struct sha1_part p = { u, SHA1_LEN };
            hmac_run(&h, &p, 1, u);
            for (int k = 0; k < SHA1_LEN; k++) t[k] ^= u[k];
        }
        memcpy(pmk + (block - 1) * SHA1_LEN, t, block == 1 ? SHA1_LEN : 12);
    }
}
