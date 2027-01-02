/* The root certificates as PEM text, linked into the kernel as read-only data: data/ca/cacert.pem as it is, the
 * set data/ca/roots.c3ca is made from (docs/network/https.md, "Root certificates"). kernel/cacerts.c installs it.
 * No instructions here: the same file serves every architecture. */
    .section .rodata.ca_data, "a"
    .globl ca_pem
    .globl ca_pem_end
ca_pem:
    .incbin "data/ca/cacert.pem"
ca_pem_end:
