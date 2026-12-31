/* Builds a small NTFS volume in a disk held in memory, for the tests of lib/diskscan.c and lib/diskguard.c.
 * Include it after declaring `disk`, the bytes of the disk in 512-byte sectors. */
#pragma once
#include <string.h>

static inline void p16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void p32(uint8_t *p, unsigned v) { p16(p, v); p16(p + 2, v >> 16); }

static inline void p64(uint8_t *p, uint64_t v) { p32(p, (unsigned)v); p32(p + 4, (unsigned)(v >> 32)); }

/* The update sequence of an NTFS structure of 'len' bytes: its last two bytes of every 512 move to the array */
static void protect(uint8_t *b, unsigned len)
{
    p16(b + 4, 40); p16(b + 6, len / 512 + 1); p16(b + 40, 0x0101);
    for (unsigned i = 1; i <= len / 512; i++) {
        memcpy(b + 40 + 2 * i, b + i * 512 - 2, 2);
        p16(b + i * 512 - 2, 0x0101);
    }
}

/* One index entry at b with this name; returns its length. name NULL: the last entry. */
static unsigned entry(uint8_t *b, const char *name)
{
    if (name) p64(b, 64);                               /* not one of the file system's own files */
    unsigned n = name ? (unsigned)strlen(name) : 0, klen = name ? 66 + 2 * n : 0, len = (16 + klen + 7) & ~7u;
    p16(b + 8, len); p16(b + 10, klen); p16(b + 12, name ? 0 : 2);
    if (name) {
        b[16 + 64] = (uint8_t)n;
        for (unsigned i = 0; i < n; i++) b[16 + 66 + 2 * i] = (uint8_t)name[i];
    }
    return len;
}

/* An index node: the header at h, entries from h + 24; 'in_root' is a name, or NULL */
static unsigned node(uint8_t *h, const char *name)
{
    unsigned at = 24;
    if (name) at += entry(h + at, name);
    at += entry(h + at, NULL);
    p32(h, 24); p32(h + 4, at);
    return at;
}

/* An NTFS volume of 8192 sectors, 4 KB clusters: the MFT at cluster 4, the root's index block at cluster 20.
 * 'small' is a name kept in the root's record, 'far' one in its index block (NULL: there is none). */
static inline void ntfs_volume(uint64_t at, const char *label, const char *small, const char *far)
{
    uint8_t *v = disk + at * 512;
    memset(v, 0, 8192 * 512);
    memcpy(v + 3, "NTFS    ", 8); p16(v + 11, 512); v[13] = 8; p64(v + 40, 8192); p64(v + 48, 4);
    v[64] = 0xF6; v[68] = 1; p16(v + 510, 0xAA55);
    for (unsigned n = 3; n <= 5; n += 2) {
        uint8_t *r = v + 4 * 4096 + n * 1024, *a = r + 56;
        memcpy(r, "FILE", 4); p16(r + 20, 56); p16(r + 22, n == 5 ? 3 : 1);
        if (n == 3) {                                   /* $VOLUME_NAME */
            unsigned len = (unsigned)strlen(label);
            p32(a, 0x60); p32(a + 4, (24 + 2 * len + 7) & ~7u); p32(a + 16, 2 * len); p16(a + 20, 24);
            for (unsigned i = 0; i < len; i++) a[24 + 2 * i] = (uint8_t)label[i];
            a += (24 + 2 * len + 7) & ~7u;
        } else {                                        /* $INDEX_ROOT "$I30" */
            a[9] = 4; p16(a + 10, 24);
            memcpy(a + 24, "$\0I\0" "3\0" "0\0", 8);
            uint8_t *val = a + 32;
            unsigned used = node(val + 16, small), vlen = 16 + used;
            if (far) {                                  /* the last entry points to the index block 0 */
                uint8_t *last = val + 16 + used - 16;
                p16(last + 8, 24); p16(last + 12, 3); p64(last + 16, 0);
                used += 8; vlen += 8; p32(val + 16 + 4, used); val[16 + 12] = 1;
            }
            p32(a, 0x90); p32(a + 4, (32 + vlen + 7) & ~7u); p32(a + 16, vlen); p16(a + 20, 32);
            a += (32 + vlen + 7) & ~7u;
            if (far) {                                  /* $INDEX_ALLOCATION: one cluster at 20 */
                p32(a, 0xA0); p32(a + 4, 72); a[8] = 1; p16(a + 32, 64); p64(a + 48, 4096);
                a[64] = 0x11; a[65] = 1; a[66] = 20;
                a += 72;
                p32(a, 0xB0); p32(a + 4, 40); a[9] = 4; p16(a + 10, 24); p32(a + 16, 8); p16(a + 20, 32);
                memcpy(a + 24, "$\0I\0" "3\0" "0\0", 8);
                a[32] = 1;                              /* $BITMAP: the block is used */
                a += 40;
            }
        }
        p32(a, 0xFFFFFFFFu);
        protect(r, 1024);
    }
    if (far) {
        uint8_t *x = v + 20 * 4096;
        memcpy(x, "INDX", 4);
        node(x + 24, NULL);
        unsigned n = 24 + 24;                           /* entries past the update sequence */
        p32(x + 24, n - 24 + 24);
        unsigned used = 48 + entry(x + 24 + 48, far);
        used += entry(x + 24 + used, NULL);
        p32(x + 24, 48); p32(x + 28, used);
        protect(x, 4096);
    }
}
