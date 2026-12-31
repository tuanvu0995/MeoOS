/* lib/bt/crypto.c against published values: FIPS 197 appendix C.1, RFC 4493 section 4, and the sample data of
 * the Bluetooth Core Specification (Vol 3, Part H, appendix D; c1 and s1 from section 2.2). */
#include <string.h>
#include "test.h"
#include "aes.h"
#include "../../lib/bt/crypto.h"

static void hex(uint8_t *out, const char *s)
{
    for (; s[0] && s[1]; s += 2, out++) {
        unsigned v;
        sscanf(s, "%2x", &v);
        *out = (uint8_t)v;
    }
}

#define SAME(out, text) do { uint8_t want_[16]; hex(want_, text); CHECK(!memcmp(out, want_, 16)); } while (0)

int main(void)
{
    uint8_t k[16], m[64], out[16], out2[16], u[32], v[32], x[16], n1[16], n2[16], a1[7], a2[7], w[32], r[16];

    hex(k, "000102030405060708090a0b0c0d0e0f");
    hex(m, "00112233445566778899aabbccddeeff");
    aes128_encrypt(k, m, out);
    SAME(out, "69c4e0d86a7b0430d8cdb78070b4c55a");

    hex(k, "2b7e151628aed2a6abf7158809cf4f3c");
    hex(m, "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
           "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    bt_aes_cmac(k, m, 0, out);  SAME(out, "bb1d6929e95937287fa37d129b756746");
    bt_aes_cmac(k, m, 16, out); SAME(out, "070a16b46b4d4144f79bdd9dd04a287c");
    bt_aes_cmac(k, m, 40, out); SAME(out, "dfa66747de9ae63030ca32611497c827");
    bt_aes_cmac(k, m, 64, out); SAME(out, "51f0bebf7e3b9d92fc49741779363cfe");

    hex(u, "20b003d2f297be2c5e2c83a7e9f9a5b9eff49111acf4fddbcc0301480e359de6");
    hex(v, "55188b3d32f6bb9a900afcfbeed4e72a59cb9ac2f19d7cfb6b4fdd49f47fc5fd");
    hex(x, "d5cb8454d177733effffb2ec712baeab");
    bt_f4(u, v, x, 0, out);
    SAME(out, "f2c916f107a9bd1cf1eda1bea974872d");

    hex(w, "ec0234a357c8ad05341010a60a397d9b99796b13b4f866f1868d34f373bfa698");
    hex(n1, "d5cb8454d177733effffb2ec712baeab");
    hex(n2, "a6e8e7cc25a75f6e216583f7ff3dc4cf");
    hex(a1, "00561237" "37bfce");
    hex(a2, "00a71370" "2dcfc1");
    bt_f5(w, n1, n2, a1, a2, out, out2);
    SAME(out, "2965f176a1084a02fd3f6a20ce636e20");
    SAME(out2, "6986791169d7cd23980522b594750a38");

    uint8_t mac[16], io[3] = { 1, 1, 2 };
    memcpy(mac, out, 16);
    hex(r, "12a3343bb453bb5408da42d20c2d0fc8");
    bt_f6(mac, n1, n2, r, io, a1, a2, out);
    SAME(out, "e3c473989cd0e8c5d26c0b09da958f61");

    uint8_t zero[16] = { 0 }, preq[7], pres[7], ia[6], ra[6];
    hex(r, "5783d52156ad6f0e6388274ec6702ee0");
    hex(preq, "07071000000101");
    hex(pres, "05000800000302");
    hex(ia, "a1a2a3a4a5a6");
    hex(ra, "b1b2b3b4b5b6");
    bt_c1(zero, r, preq, pres, 1, ia, 0, ra, out);
    SAME(out, "1e1e3fef878988ead2a74dc5bef13b86");

    hex(n1, "000f0e0d0c0b0a091122334455667788");
    hex(n2, "010203040506070899aabbccddeeff00");
    bt_s1(zero, n1, n2, out);
    SAME(out, "9a1fe1f0e8b0f49b5b4216ae796da062");

    return test_end("bt_crypto_test");
}
