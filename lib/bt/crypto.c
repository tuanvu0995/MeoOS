/* AES-CMAC (RFC 4493) and the pairing functions of crypto.h, on the AES of lib/aes.c. Checked against
 * published vectors in tests/host/bt_crypto_test.c. */
#include <string.h>
#include "aes.h"
#include "crypto.h"

/* Multiply by x in GF(2^128): derives the CMAC subkeys */
static void dbl(uint8_t b[16])
{
    uint8_t carry = b[0] >> 7;
    for (int i = 0; i < 15; i++) b[i] = (uint8_t)(b[i] << 1) | (b[i + 1] >> 7);
    b[15] = (uint8_t)(b[15] << 1) ^ (uint8_t)(carry * 0x87);
}

void bt_aes_cmac(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16])
{
    static const uint8_t zero[16];
    uint8_t sub[16], x[16] = { 0 }, last[16] = { 0 };
    aes128_encrypt(key, zero, sub);
    dbl(sub);
    while (len > 16) {
        for (int i = 0; i < 16; i++) x[i] ^= msg[i];
        aes128_encrypt(key, x, x);
        msg += 16;
        len -= 16;
    }
    if (len) memcpy(last, msg, len);
    if (len < 16) { last[len] = 0x80; dbl(sub); }
    for (int i = 0; i < 16; i++) x[i] ^= last[i] ^ sub[i];
    aes128_encrypt(key, x, mac);
}

void bt_f4(const uint8_t u[32], const uint8_t v[32], const uint8_t x[16], uint8_t z, uint8_t out[16])
{
    uint8_t m[65];
    memcpy(m, u, 32);
    memcpy(m + 32, v, 32);
    m[64] = z;
    bt_aes_cmac(x, m, sizeof m, out);
}

void bt_f5(const uint8_t w[32], const uint8_t n1[16], const uint8_t n2[16], const uint8_t a1[7],
           const uint8_t a2[7], uint8_t mackey[16], uint8_t ltk[16])
{
    static const uint8_t salt[16] = { 0x6c,0x88,0x83,0x91,0xaa,0xf5,0xa5,0x38,0x60,0x37,0x0b,0xdb,0x5a,0x60,0x83,0xbe };
    uint8_t t[16], m[53] = { 0, 'b', 't', 'l', 'e' };
    bt_aes_cmac(salt, w, 32, t);
    memcpy(m + 5, n1, 16);
    memcpy(m + 21, n2, 16);
    memcpy(m + 37, a1, 7);
    memcpy(m + 44, a2, 7);
    m[51] = 0x01;                   /* length of the result: 256 bits */
    m[52] = 0x00;
    bt_aes_cmac(t, m, sizeof m, mackey);
    m[0] = 1;
    bt_aes_cmac(t, m, sizeof m, ltk);
    memset(t, 0, sizeof t);
}

void bt_f6(const uint8_t w[16], const uint8_t n1[16], const uint8_t n2[16], const uint8_t r[16],
           const uint8_t iocap[3], const uint8_t a1[7], const uint8_t a2[7], uint8_t out[16])
{
    uint8_t m[65];
    memcpy(m, n1, 16);
    memcpy(m + 16, n2, 16);
    memcpy(m + 32, r, 16);
    memcpy(m + 48, iocap, 3);
    memcpy(m + 51, a1, 7);
    memcpy(m + 58, a2, 7);
    bt_aes_cmac(w, m, sizeof m, out);
}

void bt_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
           uint8_t iat, const uint8_t ia[6], uint8_t rat, const uint8_t ra[6], uint8_t out[16])
{
    uint8_t p1[16], p2[16] = { 0 };
    memcpy(p1, pres, 7);
    memcpy(p1 + 7, preq, 7);
    p1[14] = rat;
    p1[15] = iat;
    memcpy(p2 + 4, ia, 6);
    memcpy(p2 + 10, ra, 6);
    for (int i = 0; i < 16; i++) p1[i] ^= r[i];
    aes128_encrypt(k, p1, p1);
    for (int i = 0; i < 16; i++) p1[i] ^= p2[i];
    aes128_encrypt(k, p1, out);
}

void bt_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16])
{
    uint8_t r[16];
    memcpy(r, r1 + 8, 8);
    memcpy(r + 8, r2 + 8, 8);
    aes128_encrypt(k, r, out);
}

void bt_ah(const uint8_t irk[16], const uint8_t prand[3], uint8_t hash[3])
{
    uint8_t m[16] = { 0 };
    memcpy(m + 13, prand, 3);
    aes128_encrypt(irk, m, m);
    memcpy(hash, m + 13, 3);
}

bool bt_equal(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= x[i] ^ y[i];
    return diff == 0;
}
