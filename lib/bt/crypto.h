/* The cryptography of Bluetooth LE pairing (Core Specification, Vol 3, Part H, 2.2): AES-128 encryption and
 * the functions built on it. All values here are most significant byte first, as the specification writes
 * them; the protocol code reverses the wire format. Elliptic-curve work is done by the controller. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

void bt_aes_cmac(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16]);
/* LE Secure Connections */
void bt_f4(const uint8_t u[32], const uint8_t v[32], const uint8_t x[16], uint8_t z, uint8_t out[16]);
void bt_f5(const uint8_t w[32], const uint8_t n1[16], const uint8_t n2[16], const uint8_t a1[7],
           const uint8_t a2[7], uint8_t mackey[16], uint8_t ltk[16]);
void bt_f6(const uint8_t w[16], const uint8_t n1[16], const uint8_t n2[16], const uint8_t r[16],
           const uint8_t iocap[3], const uint8_t a1[7], const uint8_t a2[7], uint8_t out[16]);
/* LE legacy pairing */
void bt_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
           uint8_t iat, const uint8_t ia[6], uint8_t rat, const uint8_t ra[6], uint8_t out[16]);
void bt_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16]);
/* Resolvable private addresses: the 24-bit hash of prand under irk */
void bt_ah(const uint8_t irk[16], const uint8_t prand[3], uint8_t hash[3]);
/* Compares without leaking where the first difference is */
bool bt_equal(const void *a, const void *b, size_t n);
