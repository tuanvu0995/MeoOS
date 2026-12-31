/* SHA-1 and what WPA2 builds on it: HMAC, the 802.11 PRF and PBKDF2 (the password to the pairwise master key).
 * SHA-1 is what WPA2-PSK specifies; do not use it for anything else. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define SHA1_LEN 20

struct sha1_part { const void *p; size_t len; };

/* HMAC-SHA1 of the parts one after the other (at most 4) */
void hmac_sha1(const uint8_t *key, size_t key_len, const struct sha1_part *parts, int nparts, uint8_t out[SHA1_LEN]);
void wpa_prf(const uint8_t key[32], const char *label, const uint8_t *data, size_t data_len, uint8_t *out, size_t out_len);
/* PBKDF2-HMAC-SHA1 with 4096 rounds, 32 bytes: IEEE 802.11 annex J */
void wpa_passphrase_to_pmk(const char *pass, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32]);
