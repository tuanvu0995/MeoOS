/* The root certificates for programs that bring their own TLS (kernel/cacerts.c, docs/network/https.md) */
#pragma once

/* Make the PEM file hold the certificates of the running system. Once per boot, when the disk is mounted. */
void cacerts_init(void);
