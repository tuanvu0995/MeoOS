/* A/B boot state and update image checks, shared by the stage loader and the kernel (see ab.h).
 * Architecture independent. No heap, no kernel services: only the ab_io callbacks, SHA-256 and Ed25519. */
#include "ab.h"
#include "sha256.h"
#include "monocypher-ed25519.h"
#include "update_pubkey.h"              /* generated: AB_PUBKEY_BYTES, AB_PUBKEY_IS_TEST */

void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int   memcmp(const void *, const void *, size_t);

const uint8_t ab_pubkey[32] = { AB_PUBKEY_BYTES };
const bool ab_pubkey_is_test = AB_PUBKEY_IS_TEST;
#ifndef AB_SPARE_PUBKEYS
#define AB_SPARE_PUBKEYS                /* more keys, each as { 32 bytes }, followed by a comma */
#endif

static char *put_number(char *p, uint32_t v)
{
    char digits[10];
    int n = 0;
    do digits[n++] = (char)('0' + v % 10); while (v /= 10);
    while (n) *p++ = digits[--n];
    return p;
}

const char *ab_version_text(uint32_t version, char out[AB_VERSION_TEXT])
{
    char *p = out;
    if (version < 1024) p = put_number(p, version);
    else {
        p = put_number(p, version >> 20);
        *p++ = '.';
        p = put_number(p, version >> 10 & 1023);
        *p++ = '.';
        p = put_number(p, version & 1023);
    }
    *p = 0;
    return out;
}

uint64_t ab_build_number(const char *name)
{
    const char *digits = NULL;
    for (const char *p = name; *p; p++)
        if (*p == '+') digits = p + 1;
    if (!digits) return 0;
    uint64_t n = 0;
    for (int i = 0; digits[i]; i++) {
        if (digits[i] < '0' || digits[i] > '9' || i >= 18) return 0;
        n = n * 10 + (uint64_t)(digits[i] - '0');
    }
    return n;
}

int ab_image_order(uint32_t a, const char *a_name, uint32_t b, const char *b_name)
{
    if (a != b) return a < b ? -1 : 1;
    uint64_t x = ab_build_number(a_name), y = ab_build_number(b_name);
    return x < y ? -1 : x > y;
}

const char *ab_strerror(int err)
{
    switch (err) {
    case 0:              return "ok";
    case AB_E_IO:        return "disk I/O error";
    case AB_E_MAGIC:     return "not a MeoOS update image";
    case AB_E_FORMAT:    return "unsupported image format";
    case AB_E_TARGET:    return "image is for other hardware";
    case AB_E_SIZE:      return "bad image size";
    case AB_E_SIGNATURE: return "bad signature";
    case AB_E_HASH:      return "payload hash mismatch";
    case AB_E_NOSTATE:   return "no valid boot state";
    case AB_E_OLDFORMAT: return "the disk has superblock format 1, format 2 is needed: rebuild the disk image with tools/c3update.py disk";
    }
    return "error";
}

const char *ab_result_name(int res)
{
    switch (res) {
    case AB_RES_OK:                  return "ok";
    case AB_RES_ROLLBACK_NO_CONFIRM: return "rolled back: new system was never confirmed healthy";
    case AB_RES_ROLLBACK_VERIFY:     return "rolled back: new system failed verification at boot";
    case AB_RES_FALLBACK_ACTIVE_BAD: return "fallback: active slot failed verification";
    case AB_RES_STATE_REBUILT:       return "boot state rebuilt from the slots";
    case AB_RES_STATE_UNSAVED:       return "the boot state could not be saved";
    }
    return "?";
}

const char *ab_status_name(int status)
{
    static const char names[][8] = { "empty", "writing", "pending", "good", "bad" };      /* no pointers: the UEFI stage */
    return status >= 0 && status <= AB_SLOT_BAD ? names[status] : "?";
}

uint32_t ab_crc32(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* Little-endian fields of an on-disk structure, read byte by byte: no alignment or byte order assumed */
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }

int ab_super_load(const struct ab_io *io, struct ab_super *sb)
{
    uint8_t raw[AB_SUPER_DISK_SIZE];
    if (io->read(AB_SUPER_OFF, raw, sizeof(raw))) return AB_E_IO;
    if (!memcmp(raw, AB_SUPER_MAGIC_V1, 8)) return AB_E_OLDFORMAT;
    if (memcmp(raw, AB_SUPER_MAGIC, 8)) return AB_E_MAGIC;
    memcpy(sb->magic, raw, 8);
    sb->format      = le32(raw + 8);
    sb->block       = le32(raw + 12);
    sb->slot_off[0] = le64(raw + 16);
    sb->slot_off[1] = le64(raw + 24);
    sb->slot_size   = le64(raw + 32);
    sb->data_off    = le64(raw + 40);
    sb->data_size   = le64(raw + 48);
    sb->flags       = le32(raw + 56);
    sb->crc         = le32(raw + 60);
    if (sb->crc != ab_crc32(raw, AB_SUPER_DISK_SIZE - 4)) return AB_E_FORMAT;
    if (sb->format != AB_SUPER_FORMAT || sb->block != AB_BLOCK || sb->flags != 0) return AB_E_FORMAT;
    /* whole blocks everywhere */
    if (sb->slot_off[0] % AB_BLOCK || sb->slot_off[1] % AB_BLOCK || sb->slot_size % AB_BLOCK ||
        sb->data_off % AB_BLOCK || sb->data_size % AB_BLOCK) return AB_E_FORMAT;
    if (sb->slot_size < 2 * AB_BLOCK || sb->slot_size > AB_SLOT_SIZE_MAX || sb->data_size == 0) return AB_E_FORMAT;
    /* in this order and without overlap: the first megabyte, slot A, slot B, data. Each "end" is
     * checked against overflow before it is used (slot_size is below 4 GB, so only the offsets can wrap). */
    if (sb->slot_off[0] < AB_META_SIZE || sb->slot_off[0] > UINT64_MAX - sb->slot_size) return AB_E_FORMAT;
    if (sb->slot_off[1] < sb->slot_off[0] + sb->slot_size || sb->slot_off[1] > UINT64_MAX - sb->slot_size) return AB_E_FORMAT;
    if (sb->data_off < sb->slot_off[1] + sb->slot_size || sb->data_off > UINT64_MAX - sb->data_size) return AB_E_FORMAT;
    return 0;
}

static bool state_valid(const struct ab_state *s)
{
    return s->magic == AB_STATE_MAGIC && s->crc == ab_crc32(s, offsetof(struct ab_state, crc)) &&
           s->active <= 1 && (s->pending <= 1 || s->pending == AB_NONE);
}

/* Reads both copies. Returns the index of the newest valid one (-1: none) and that of the one to
 * overwrite next (the invalid or older one). */
static int state_scan(const struct ab_io *io, struct ab_state *newest, int *victim)
{
    struct ab_state s[2];
    bool ok[2];
    for (int i = 0; i < 2; i++)
        ok[i] = io->read(io->state_base + AB_STATE_OFF(i), &s[i], sizeof(s[i])) == 0 && state_valid(&s[i]);
    int best = -1;
    if (ok[0] && ok[1]) best = (int32_t)(s[1].seq - s[0].seq) > 0 ? 1 : 0;
    else if (ok[0]) best = 0;
    else if (ok[1]) best = 1;
    if (victim) *victim = best < 0 ? 0 : 1 - best;
    if (best >= 0 && newest) *newest = s[best];
    return best;
}

int ab_state_load(const struct ab_io *io, struct ab_state *st, int *copy)
{
    int best = state_scan(io, st, NULL);
    if (copy) *copy = best;
    return best < 0 ? AB_E_NOSTATE : 0;
}

void ab_state_init(struct ab_state *st)
{
    memset(st, 0, sizeof(*st));
    st->magic = AB_STATE_MAGIC;
    st->active = st->last_good = AB_SLOT_A;
    st->pending = st->failed_slot = AB_NONE;
}

int ab_state_save(const struct ab_io *io, struct ab_state *st)
{
    struct ab_state cur, back;
    int victim, best = state_scan(io, &cur, &victim);
    static uint8_t block[AB_BLOCK] __attribute__((aligned(16)));
    st->magic = AB_STATE_MAGIC;
    st->seq = best < 0 ? 1 : cur.seq + 1;
    st->crc = ab_crc32(st, offsetof(struct ab_state, crc));
    memset(block, 0, sizeof(block));
    memcpy(block, st, sizeof(*st));
    if (io->write(io->state_base + AB_STATE_OFF(victim), block, sizeof(block))) return AB_E_IO;
    if (io->sync && io->sync()) return AB_E_IO;
    if (io->read(io->state_base + AB_STATE_OFF(victim), &back, sizeof(back)) || memcmp(&back, st, sizeof(back))) return AB_E_IO;
    return 0;
}

int ab_image_check_header(const struct ab_image *h, uint64_t slot_size)
{
    if (memcmp(h->magic, AB_IMG_MAGIC, 8)) return AB_E_MAGIC;
    if (h->format != 1 || h->header_size != AB_IMG_HDR || h->flags != 0) return AB_E_FORMAT;
    if (memcmp(h->target, AB_IMG_TARGET, sizeof(AB_IMG_TARGET))) return AB_E_TARGET;
    if (h->payload_size == 0 || h->payload_size > slot_size - AB_IMG_HDR) return AB_E_SIZE;
    if (h->load_addr != AB_LOAD_ADDR || h->entry != h->load_addr) return AB_E_FORMAT;
    if (h->name[sizeof(h->name) - 1]) return AB_E_FORMAT;

    /* signed message: purpose, zero byte, SHA-256 of the header up to the signature */
    uint8_t msg[sizeof(AB_SIG_PURPOSE) + 32];
    struct sha256 s;
    memcpy(msg, AB_SIG_PURPOSE, sizeof(AB_SIG_PURPOSE));
    sha256_init(&s);
    sha256_update(&s, h, AB_IMG_SIGNED_LEN);
    sha256_final(&s, msg + sizeof(AB_SIG_PURPOSE));
    static const uint8_t keys[][32] = { { AB_PUBKEY_BYTES }, AB_SPARE_PUBKEYS };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (!crypto_ed25519_check(h->signature, i ? keys[i] : ab_pubkey, msg, sizeof(msg))) return 0;
    return AB_E_SIGNATURE;
}

int ab_slot_verify(const struct ab_io *io, const struct ab_super *sb, int slot, struct ab_image *h,
                   void *buf, uint32_t buflen, void *load)
{
    uint64_t base = sb->slot_off[slot];
    if (io->read(base, h, sizeof(*h))) return AB_E_IO;
    int err = ab_image_check_header(h, sb->slot_size);
    if (err) return err;
    struct sha256 s;
    uint8_t digest[32];
    sha256_init(&s);
    for (uint32_t off = 0; off < h->payload_size; ) {
        uint32_t n = h->payload_size - off < buflen ? h->payload_size - off : buflen;
        void *dst = load ? (uint8_t *)load + off : buf;
        if (io->read(base + AB_IMG_HDR + off, dst, n)) return AB_E_IO;
        sha256_update(&s, dst, n);
        off += n;
    }
    sha256_final(&s, digest);
    return memcmp(digest, h->payload_sha256, 32) ? AB_E_HASH : 0;
}

/* ---- write guard (see ab.h) ---- */
void ab_guard_protect_system(struct ab_guard *g, uint64_t end)
{
    if (end > g->sys_end) g->sys_end = end;
}

void ab_guard_lock_readonly(struct ab_guard *g, uint64_t start, uint64_t end)
{
    if (g->nro < AB_GUARD_RO_MAX) {
        g->ro[g->nro].start = start;
        g->ro[g->nro].end = end;
        g->nro++;
    } else {                                /* cannot record it: lock everything */
        g->sys_end = UINT64_MAX;
        g->ro[0].start = 0;
        g->ro[0].end = UINT64_MAX;
    }
}

bool ab_write_allowed(struct ab_guard *g, uint64_t addr, uint32_t len, bool sys)
{
    uint64_t end = addr + len;
    bool ok = end >= addr && (sys ? end <= g->sys_end : addr >= g->sys_end);    /* end < addr: the range wraps around */
    for (int i = 0; i < g->nro && ok; i++) ok = !(addr < g->ro[i].end && end > g->ro[i].start);
    if (!ok) g->refused++;
    return ok;
}
