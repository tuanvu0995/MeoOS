/* The system slots of an installed disk (slotload.h). Part of the UEFI stage, built like efi.c: position independent, no
 * global variable, and nothing called from the rest of the kernel. */
#pragma GCC visibility push(hidden)
#include "slotload.h"

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static bool same(const void *a, const void *b, unsigned n)
{
    const uint8_t *x = a, *y = b;
    while (n--) if (*x++ != *y++) return false;
    return true;
}

static uint32_t crc32_more(uint32_t c, const uint8_t *p, uint32_t n)
{
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return c;
}

/* The three partitions this file looks for, by type (include/installwrite.h) and, for the slots, name */
enum { PART_STATE, PART_SLOT_A, PART_SLOT_B, PARTS };

static int part_of(const uint8_t *e)
{
    static const uint8_t state[16] = { 0xa5, 0x85, 0x15, 0x28, 0x44, 0xac, 0x45, 0x40,
                                       0x90, 0xfa, 0x51, 0x19, 0x38, 0x26, 0x7e, 0x38 };
    static const uint8_t slot[16] = { 0x42, 0x92, 0x5f, 0x95, 0xd5, 0x57, 0x29, 0x42,
                                      0xbd, 0x7c, 0x46, 0x1d, 0xcb, 0x72, 0xa1, 0xfb };
    static const char name[] = "MeoOS system ";
    if (same(e, state, 16)) return PART_STATE;
    if (!same(e, slot, 16)) return -1;
    for (unsigned i = 0; i < sizeof(name) - 1; i++)
        if (e[56 + 2 * i] != (uint8_t)name[i] || e[57 + 2 * i]) return -1;
    const uint8_t *tail = e + 56 + 2 * (sizeof(name) - 1);
    if ((tail[0] != 'A' && tail[0] != 'B') || tail[1] || tail[2] || tail[3]) return -1;
    return tail[0] == 'A' ? PART_SLOT_A : PART_SLOT_B;
}

enum slot_result slot_find(const struct slot_disk *d, struct slot_layout *out, void *work)
{
    uint8_t *buf = work;
    uint32_t bs = d->block_size;
    if (bs < 512 || bs > 4096 || (bs & (bs - 1)) || d->blocks < 3) return SLOT_NONE;
    if (!d->read(d->ctx, 1, buf, bs)) return SLOT_UNREADABLE;
    uint32_t size = le32(buf + 12), crc = le32(buf + 16);
    if (!same(buf, "EFI PART", 8) || size < 92 || size > bs) return SLOT_NONE;
    for (int i = 16; i < 20; i++) buf[i] = 0;
    if (~crc32_more(~0u, buf, size) != crc) return SLOT_NONE;
    uint64_t lba = le64(buf + 72), usable = le64(buf + 40), usable_last = le64(buf + 48);
    for (unsigned i = 0; i < 16; i++) out->disk_guid[i] = buf[56 + i];
    if (usable < 3 || usable_last >= d->blocks || usable > usable_last) return SLOT_NONE;
    uint64_t table = lba;
    uint32_t count = le32(buf + 80), esize = le32(buf + 84), want = le32(buf + 88);
    if (esize < 128 || esize > bs || bs % esize || !count || count > 1024) return SLOT_NONE;
    uint32_t bytes = count * esize, got = ~0u;
    uint64_t first[PARTS] = { 0 }, sectors[PARTS] = { 0 };
    unsigned seen[PARTS] = { 0 };
    for (uint32_t done = 0; done < bytes; lba++) {
        if (lba >= d->blocks || !d->read(d->ctx, lba, buf, bs)) return SLOT_UNREADABLE;
        uint32_t n = bytes - done < bs ? bytes - done : bs;
        got = crc32_more(got, buf, n);
        for (uint32_t at = 0; at + esize <= n; at += esize) {
            int k = part_of(buf + at);
            if (k < 0) continue;
            uint64_t a = le64(buf + at + 32), b = le64(buf + at + 40);
            if (a < usable || a > b || b > usable_last) return SLOT_NONE;
            first[k] = a;
            sectors[k] = b - a + 1;
            seen[k]++;
        }
        done += n;
    }
    if (~got != want) return SLOT_NONE;
    /* exactly one of each, and no two on the same sectors: these are the ranges that get written */
    for (int k = 0; k < PARTS; k++) {
        if (seen[k] != 1) return SLOT_NONE;
        for (int j = 0; j < k; j++)
            if (first[k] < first[j] + sectors[j] && first[j] < first[k] + sectors[k]) return SLOT_NONE;
    }
    /* no other partition on them either: the table once more, now that the three ranges are known */
    lba = table;
    for (uint32_t done = 0; done < bytes; lba++) {
        if (!d->read(d->ctx, lba, buf, bs)) return SLOT_UNREADABLE;
        uint32_t n = bytes - done < bs ? bytes - done : bs;
        for (uint32_t at = 0; at + esize <= n; at += esize) {
            static const uint8_t unused[16];
            const uint8_t *e = buf + at;
            if (same(e, unused, 16) || part_of(e) >= 0) continue;      /* the three were compared above */
            uint64_t a = le64(e + 32), b = le64(e + 40);
            for (int k = 0; k < PARTS; k++)
                if (a < first[k] + sectors[k] && first[k] <= b) return SLOT_NONE;
        }
        done += n;
    }
    uint64_t small = sectors[PART_SLOT_A] < sectors[PART_SLOT_B] ? sectors[PART_SLOT_A] : sectors[PART_SLOT_B];
    out->state_off = first[PART_STATE] * bs;
    out->state_size = sectors[PART_STATE] * bs;
    out->slot_off[0] = first[PART_SLOT_A] * bs;
    out->slot_off[1] = first[PART_SLOT_B] * bs;
    out->slot_size = small * bs < AB_SLOT_SIZE_MAX ? small * bs : AB_SLOT_SIZE_MAX;
    return out->state_size >= AB_STATE_OFF(1) + AB_BLOCK && out->slot_size >= 2 * AB_BLOCK ? SLOT_OK : SLOT_NONE;
}

uint32_t slot_entry(const uint8_t *image, uint32_t size)
{
    if (size < 4096) return 0;
    uint32_t pe = le32(image + 0x3c);
    if (image[0] != 'M' || image[1] != 'Z' || pe > 4096 - 44 || !same(image + pe, "PE\0\0", 4)) return 0;
    uint32_t entry = le32(image + pe + 24 + 16);
    return entry < size ? entry : 0;
}
