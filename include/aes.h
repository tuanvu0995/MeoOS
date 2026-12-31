/* AES-128 (FIPS 197) and key unwrap (RFC 3394), for the radios' key exchanges. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

void aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void aes128_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
/* len: of the wrapped data (a multiple of 8, at least 24); out gets len - 8 bytes. False, out wiped, if the
 * data was not wrapped with this key. */
bool aes128_unwrap(const uint8_t kek[16], const uint8_t *in, size_t len, uint8_t *out);
