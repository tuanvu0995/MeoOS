/* GPT partition tables (include/gpt.h): the layout of the UEFI specification.
 *
 *   sector 0         protective MBR: one entry of type 0xEE over the drive
 *   sector 1         primary header
 *   sector 2..       primary entry array (16 KiB in the tables written here)
 *   ...              usable area
 *   ..last-1         backup entry array
 *   last sector      backup header
 *
 * On-disk fields are little endian and are read and written byte by byte: no alignment or byte order assumed. */
#include "gpt.h"
#include "utf8.h"

#define HDR_SIZE        92u                 /* bytes of the header this code knows */
#define REVISION        0x00010000u
#define ENTRY_SIZE      128u                /* bytes of an entry this code writes */
#define ARRAY_MAX       (1u << 20)          /* bytes of an entry array this code will read */
#define MBR_ENTRIES     446
#define MBR_PROTECTIVE  0xEE

const uint8_t gpt_type_senfs[16] = { 0xad, 0xb2, 0xb6, 0x44, 0x8e, 0x24, 0xb3, 0x46,
                                     0xa8, 0x5b, 0x3a, 0x7e, 0x77, 0xde, 0xca, 0xe0 };

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

/* CRC-32 (IEEE, reflected), continued: start with 0 and pass the result back in */
static uint32_t crc32_add(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = data;
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

static bool is_zero(const uint8_t *p, size_t n)
{
    while (n--) if (*p++) return false;
    return true;
}

static bool sector_size_ok(uint32_t s) { return s >= 512 && s <= GPT_SECTOR_MAX && !(s & (s - 1)); }
/* Sectors of the entry array of a table written here */
static uint64_t array_sectors(uint32_t sector_size) { return GPT_ENTRIES * ENTRY_SIZE / sector_size; }

/* Is [first, last] inside the usable area and free of every partition of the table? */
static bool range_free(const struct gpt_table *t, uint64_t first, uint64_t last)
{
    if (first > last || first < t->first_usable || last > t->last_usable) return false;
    for (unsigned i = 0; i < t->nparts; i++)
        if (first <= t->part[i].last && last >= t->part[i].first) return false;
    return true;
}

/* ---- reading ---- */
enum copy_state { COPY_OK, COPY_ABSENT, COPY_BAD, COPY_UNSUPPORTED, COPY_IOERR };

struct copy {
    enum copy_state state;
    int      error;                     /* COPY_IOERR: what the drive said */
    uint64_t alternate, first_usable, last_usable;
    uint8_t  disk_guid[16];
    uint32_t entries, entry_size, crc;
};

/* One entry of a used slot into the table. COPY_OK, COPY_BAD or COPY_UNSUPPORTED. */
static enum copy_state take_entry(struct gpt_table *t, const uint8_t *e, uint32_t slot)
{
    uint64_t first = le64(e + 32), last = le64(e + 40);
    if (!range_free(t, first, last)) return COPY_BAD;       /* outside, backwards or on top of another */
    if (t->nparts == GPT_MAX_PARTS) return COPY_UNSUPPORTED;
    struct gpt_part *p = &t->part[t->nparts++];
    __builtin_memcpy(p->type, e, 16);
    __builtin_memcpy(p->guid, e + 16, 16);
    p->first = first;
    p->last = last;
    p->attrs = le64(e + 48);
    p->slot = slot;
    for (int i = 0; i < GPT_NAME_CHARS; i++) p->name[i] = (uint16_t)(e[56 + 2 * i] | e[57 + 2 * i] << 8);
    return COPY_OK;
}

/* Read and check the copy whose header is at lba. t: where its partitions go, or NULL to check it only. */
static struct copy load_copy(const struct gpt_io *io, uint64_t lba, struct gpt_table *t, uint8_t *buf)
{
    struct copy c = { .state = COPY_BAD };
    uint32_t ss = io->sector_size;
    if (lba >= io->sectors) { c.state = COPY_ABSENT; return c; }      /* a drive of one sector */
    int r = io->read(io->ctx, lba, buf, 1);
    if (r) { c.state = COPY_IOERR; c.error = r; return c; }
    if (__builtin_memcmp(buf, "EFI PART", 8)) { c.state = COPY_ABSENT; return c; }

    uint32_t hsize = le32(buf + 12), want = le32(buf + 16);
    if (hsize < HDR_SIZE || hsize > ss) return c;
    put32(buf + 16, 0);                                     /* the checksum is computed with its own field zero */
    if (crc32_add(0, buf, hsize) != want) return c;
    if (le32(buf + 8) != REVISION) { c.state = COPY_UNSUPPORTED; return c; }
    c.alternate = le64(buf + 32);
    c.first_usable = le64(buf + 40);
    c.last_usable = le64(buf + 48);
    __builtin_memcpy(c.disk_guid, buf + 56, 16);
    uint64_t array = le64(buf + 72);
    c.entries = le32(buf + 80);
    c.entry_size = le32(buf + 84);
    c.crc = le32(buf + 88);

    if (le64(buf + 24) != lba || c.first_usable > c.last_usable || c.last_usable >= io->sectors) return c;
    if (c.entry_size < ENTRY_SIZE || (c.entry_size & (c.entry_size - 1))) return c;
    if (c.entry_size > ss || c.entries > ARRAY_MAX / c.entry_size) { c.state = COPY_UNSUPPORTED; return c; }
    uint64_t bytes = (uint64_t)c.entries * c.entry_size, sectors = (bytes + ss - 1) / ss;
    if (array < 2 || array >= io->sectors || sectors > io->sectors - array) return c;
    if (array <= c.last_usable && array + sectors > c.first_usable) return c;      /* the array inside the usable area */

    if (t) {
        __builtin_memset(t, 0, sizeof(*t));
        __builtin_memcpy(t->disk_guid, c.disk_guid, 16);
        t->first_usable = c.first_usable;
        t->last_usable = c.last_usable;
    }
    /* The whole array is checksummed before any of it is believed; what an entry says is judged on the way and
     * counts only if the checksum turns out right. */
    uint32_t crc = 0, per = ss / c.entry_size, slot = 0;
    enum copy_state verdict = COPY_OK;
    for (uint64_t s = 0; s < sectors; s++) {
        r = io->read(io->ctx, array + s, buf, 1);
        if (r) { c.state = COPY_IOERR; c.error = r; return c; }
        uint64_t left = bytes - s * ss;
        crc = crc32_add(crc, buf, left < ss ? (size_t)left : ss);
        for (uint32_t i = 0; i < per && slot < c.entries; i++, slot++) {
            const uint8_t *e = buf + i * c.entry_size;
            if (!t || verdict != COPY_OK || is_zero(e, 16)) continue;     /* a zero type: the slot is free */
            verdict = take_entry(t, e, slot);
        }
    }
    c.state = crc == c.crc ? verdict : COPY_BAD;
    return c;
}

int gpt_read(const struct gpt_io *io, struct gpt_table *t, void *work)
{
    uint8_t *buf = work;
    if (!sector_size_ok(io->sector_size) || !io->sectors) return GPT_E_INVAL;
    __builtin_memset(t, 0, sizeof(*t));

    bool signature = false, protective = false, other = false;
    int mbr_error = io->read(io->ctx, 0, buf, 1);
    if (!mbr_error && buf[510] == 0x55 && buf[511] == 0xAA) {
        signature = true;
        for (int i = 0; i < 4; i++) {
            uint8_t type = buf[MBR_ENTRIES + 16 * i + 4];
            if (type == MBR_PROTECTIVE) protective = true;
            else if (type) other = true;
        }
    }
    if (other && !protective) return GPT_MBR;           /* somebody partitioned it without GPT: that is what counts */

    struct copy primary = load_copy(io, 1, t, buf);
    if (primary.state == COPY_UNSUPPORTED) return GPT_UNSUPPORTED;
    uint32_t flags = (protective && other ? GPT_F_HYBRID : 0) | (protective ? 0 : GPT_F_NO_PMBR);

    if (primary.state == COPY_OK) {
        struct copy backup = load_copy(io, primary.alternate, NULL, buf);
        if (primary.alternate <= 1 || backup.state != COPY_OK) flags |= GPT_F_BACKUP_BAD;
        else if (backup.crc != primary.crc || backup.entries != primary.entries || backup.entry_size != primary.entry_size ||
                 backup.first_usable != primary.first_usable || backup.last_usable != primary.last_usable ||
                 __builtin_memcmp(backup.disk_guid, primary.disk_guid, 16))
            flags |= GPT_F_MISMATCH;
        t->flags = flags;
        return GPT_OK;
    }

    /* A backup alone is believed only where something still says that this is a GPT drive: without that it may be
     * what a later whole-drive file system left behind. */
    bool announced = protective || primary.state == COPY_BAD || primary.state == COPY_IOERR;
    struct copy backup = load_copy(io, io->sectors - 1, announced ? t : NULL, buf);
    if (announced && backup.state == COPY_OK) {
        t->flags = flags | GPT_F_PRIMARY_BAD;
        return GPT_OK;
    }
    __builtin_memset(t, 0, sizeof(*t));
    if (mbr_error) return mbr_error;
    if (primary.state == COPY_IOERR) return primary.error;
    if (backup.state == COPY_IOERR) return backup.error;
    if (backup.state == COPY_UNSUPPORTED) return GPT_UNSUPPORTED;
    if (protective || primary.state == COPY_BAD || backup.state != COPY_ABSENT) return GPT_DAMAGED;
    return signature ? GPT_MBR : GPT_NONE;
}

/* ---- writing ---- */
static bool table_ok(const struct gpt_io *io, const struct gpt_table *t)
{
    uint64_t array = array_sectors(io->sector_size);
    if (t->nparts > GPT_MAX_PARTS || io->sectors < 2 * array + 4) return false;
    if (t->first_usable < 2 + array || t->last_usable > io->sectors - 2 - array || t->first_usable > t->last_usable)
        return false;
    struct gpt_table seen;                  /* the partitions checked so far */
    seen.first_usable = t->first_usable;
    seen.last_usable = t->last_usable;
    seen.nparts = 0;
    for (unsigned i = 0; i < t->nparts; i++) {
        const struct gpt_part *p = &t->part[i];
        if (p->slot >= GPT_ENTRIES || is_zero(p->type, 16) || !range_free(&seen, p->first, p->last)) return false;
        for (unsigned j = 0; j < i; j++) if (t->part[j].slot == p->slot) return false;
        seen.part[seen.nparts].first = p->first;
        seen.part[seen.nparts++].last = p->last;
    }
    return true;
}

/* One entry array at lba; *crc gets its checksum */
static int write_array(const struct gpt_io *io, const struct gpt_table *t, uint64_t lba, uint8_t *buf, uint32_t *crc)
{
    uint32_t ss = io->sector_size, per = ss / ENTRY_SIZE;
    *crc = 0;
    for (uint64_t s = 0; s < array_sectors(ss); s++) {
        __builtin_memset(buf, 0, ss);
        for (unsigned i = 0; i < t->nparts; i++) {
            const struct gpt_part *p = &t->part[i];
            if (p->slot / per != s) continue;
            uint8_t *e = buf + (p->slot % per) * ENTRY_SIZE;
            __builtin_memcpy(e, p->type, 16);
            __builtin_memcpy(e + 16, p->guid, 16);
            put64(e + 32, p->first);
            put64(e + 40, p->last);
            put64(e + 48, p->attrs);
            for (int c = 0; c < GPT_NAME_CHARS; c++) {
                e[56 + 2 * c] = (uint8_t)p->name[c];
                e[57 + 2 * c] = (uint8_t)(p->name[c] >> 8);
            }
        }
        *crc = crc32_add(*crc, buf, ss);
        int r = io->write(io->ctx, lba + s, buf, 1);
        if (r) return r;
    }
    return 0;
}

static int write_header(const struct gpt_io *io, const struct gpt_table *t, uint64_t lba, uint64_t other,
                        uint64_t array, uint32_t array_crc, uint8_t *buf)
{
    __builtin_memset(buf, 0, io->sector_size);
    __builtin_memcpy(buf, "EFI PART", 8);
    put32(buf + 8, REVISION);
    put32(buf + 12, HDR_SIZE);
    put64(buf + 24, lba);
    put64(buf + 32, other);
    put64(buf + 40, t->first_usable);
    put64(buf + 48, t->last_usable);
    __builtin_memcpy(buf + 56, t->disk_guid, 16);
    put64(buf + 72, array);
    put32(buf + 80, GPT_ENTRIES);
    put32(buf + 84, ENTRY_SIZE);
    put32(buf + 88, array_crc);
    put32(buf + 16, crc32_add(0, buf, HDR_SIZE));
    return io->write(io->ctx, lba, buf, 1);
}

static int write_protective_mbr(const struct gpt_io *io, uint8_t *buf)
{
    __builtin_memset(buf, 0, io->sector_size);
    uint8_t *e = buf + MBR_ENTRIES;
    e[2] = 0x02;                                            /* CHS of sector 1 */
    e[4] = MBR_PROTECTIVE;
    e[5] = e[6] = e[7] = 0xFF;                              /* CHS of the end: beyond what CHS can say */
    put32(e + 8, 1);
    put32(e + 12, io->sectors - 1 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)(io->sectors - 1));
    buf[510] = 0x55;
    buf[511] = 0xAA;
    return io->write(io->ctx, 0, buf, 1);
}

int gpt_write(const struct gpt_io *io, const struct gpt_table *t, void *work)
{
    uint8_t *buf = work;
    if (!sector_size_ok(io->sector_size) || !io->write || !io->sync || !table_ok(io, t)) return GPT_E_INVAL;
    uint64_t last = io->sectors - 1, backup_array = last - array_sectors(io->sector_size);
    uint32_t crc;
    int r;
    /* The backup first, complete and on the medium, while the old primary is still whole */
    if ((r = write_array(io, t, backup_array, buf, &crc))) return r;
    if ((r = write_header(io, t, last, 1, backup_array, crc, buf))) return r;
    if ((r = io->sync(io->ctx))) return r;
    if ((r = write_protective_mbr(io, buf))) return r;
    if ((r = write_array(io, t, 2, buf, &crc))) return r;
    if ((r = write_header(io, t, 1, last, 2, crc, buf))) return r;
    return io->sync(io->ctx);
}

static int zero_run(const struct gpt_io *io, uint64_t from, uint64_t count, const void *buf, uint32_t buf_sectors)
{
    while (count) {
        uint32_t n = count < buf_sectors ? (uint32_t)count : buf_sectors;
        int r = io->write(io->ctx, from, buf, n);
        if (r) return r;
        from += n;
        count -= n;
    }
    return 0;
}

int gpt_clear(const struct gpt_io *io, void *buf, uint32_t buf_sectors)
{
    if (!sector_size_ok(io->sector_size) || !io->write || !io->sync || !buf_sectors) return GPT_E_INVAL;
    __builtin_memset(buf, 0, (size_t)buf_sectors * io->sector_size);
    uint64_t edge = GPT_ALIGN_BYTES / io->sector_size, head = io->sectors < edge ? io->sectors : edge;
    int r = zero_run(io, 0, head, buf, buf_sectors);
    if (r) return r;
    uint64_t tail = io->sectors - head < edge ? io->sectors - head : edge;
    if ((r = zero_run(io, io->sectors - tail, tail, buf, buf_sectors))) return r;
    return io->sync(io->ctx);
}

/* ---- making a table ---- */
int gpt_new(const struct gpt_io *io, struct gpt_table *t, const uint8_t disk_guid[16])
{
    if (!sector_size_ok(io->sector_size)) return GPT_E_INVAL;
    uint64_t array = array_sectors(io->sector_size);
    if (io->sectors < 2 * array + 4) return GPT_E_NOSPC;
    __builtin_memset(t, 0, sizeof(*t));
    __builtin_memcpy(t->disk_guid, disk_guid, 16);
    t->first_usable = 2 + array;
    t->last_usable = io->sectors - 2 - array;
    return 0;
}

int gpt_span(const struct gpt_io *io, const struct gpt_table *t, uint64_t *first, uint64_t *last)
{
    if (!sector_size_ok(io->sector_size)) return GPT_E_INVAL;
    uint64_t align = GPT_ALIGN_BYTES / io->sector_size;
    if (t->first_usable > UINT64_MAX - align || t->last_usable == UINT64_MAX) return GPT_E_NOSPC;
    uint64_t from = (t->first_usable + align - 1) / align * align, end = (t->last_usable + 1) / align * align;
    if (from >= end) return GPT_E_NOSPC;
    *first = from;
    *last = end - 1;
    return 0;
}

int gpt_add(struct gpt_table *t, const uint8_t type[16], const uint8_t guid[16], uint64_t first, uint64_t last,
            const char *name)
{
    if (is_zero(type, 16) || !range_free(t, first, last)) return GPT_E_INVAL;
    if (t->nparts >= GPT_MAX_PARTS) return GPT_E_NOSPC;

    struct gpt_part p = { .first = first, .last = last };
    __builtin_memcpy(p.type, type, 16);
    __builtin_memcpy(p.guid, guid, 16);
    int len = 0, units = 0;
    while (name[len]) len++;
    for (int at = 0; at < len; ) {
        uint32_t cp;
        int n = utf8_decode(name + at, len - at, &cp);
        if (n <= 0) return GPT_E_INVAL;
        at += n;
        if (units + (cp > 0xFFFF ? 2 : 1) > GPT_NAME_CHARS) break;
        if (cp > 0xFFFF) {
            p.name[units++] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
            p.name[units++] = (uint16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
        } else {
            p.name[units++] = (uint16_t)cp;
        }
    }

    unsigned at;                            /* the table stays in slot order */
    for (at = 0; at < t->nparts && t->part[at].slot == at; at++) { }
    p.slot = at;
    for (unsigned i = t->nparts; i > at; i--) t->part[i] = t->part[i - 1];
    t->part[at] = p;
    t->nparts++;
    return 0;
}

void gpt_name(const struct gpt_part *p, char *out, size_t size)
{
    size_t used = 0;
    if (!size) return;
    for (int i = 0; i < GPT_NAME_CHARS && p->name[i]; i++) {
        uint32_t cp = p->name[i];
        if (cp >= 0xD800 && cp <= 0xDFFF) {                  /* half of a pair */
            uint32_t low = i + 1 < GPT_NAME_CHARS ? p->name[i + 1] : 0;
            if (cp < 0xDC00 && low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                i++;
            } else {
                cp = 0xFFFD;
            }
        }
        size_t n = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (used + n >= size) break;
        if (n == 1) {
            out[used] = (char)cp;
        } else {
            static const uint8_t lead[5] = { 0, 0, 0xC0, 0xE0, 0xF0 };
            for (size_t k = n - 1; k; k--, cp >>= 6) out[used + k] = (char)(0x80 | (cp & 0x3F));
            out[used] = (char)(lead[n] | cp);
        }
        used += n;
    }
    out[used] = 0;
}
