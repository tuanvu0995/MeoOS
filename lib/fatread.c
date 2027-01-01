/* Reading a FAT32 volume (include/fatread.h). FAT12, FAT16 and exFAT are not read. */
#include "fatread.h"

#define DIR_CLUSTERS_BYTES  (2u << 20)          /* a folder of FAT32 has at most 65536 entries of 32 bytes */
#define END_OF_CHAIN        0x0FFFFFF8u

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

static int sectors(struct fatread *f, uint64_t at, void *buf, uint32_t count)
{
    if (at >= f->io.sectors || count > f->io.sectors - at) return FATREAD_EIO;
    return f->io.read(f->io.ctx, at, buf, count);
}

static uint32_t run_sectors(const struct fatread *f)
{
    uint32_t n = FATREAD_RUN / f->io.sector_size;
    return f->io.max_count < n ? f->io.max_count : n;
}

static uint64_t sector_of(const struct fatread *f, uint32_t cluster) { return f->data + (uint64_t)(cluster - 2) * f->spc; }

static bool usable(const struct fatread *f, uint32_t cluster) { return cluster >= 2 && cluster - 2 < f->clusters; }

/* The cluster after `cluster`: 1 with *next, 0 at the end of the chain, or an error */
static int follow(struct fatread *f, uint32_t cluster, uint32_t *next)
{
    uint32_t ss = f->io.sector_size, at = cluster / (ss / 4);
    if (at != f->table_at) {
        f->table_at = ~0u;
        int r = sectors(f, (uint64_t)f->fat + at, f->table, 1);
        if (r) return r;
        f->table_at = at;
    }
    uint32_t v = le32(f->table + cluster % (ss / 4) * 4) & 0x0FFFFFFF;
    if (v >= END_OF_CHAIN) return 0;
    if (!usable(f, v)) return FATREAD_EIO;
    *next = v;
    return 1;
}

/* ---- the volume ---- */
static void set_label(struct fatread *f, const uint8_t *p)
{
    unsigned n = 11;
    while (n && p[n - 1] == ' ') n--;
    for (unsigned i = 0; i < n; i++) f->label[i] = p[i] >= 32 && p[i] < 127 && p[i] != '/' ? (char)p[i] : '?';
    f->label[n] = 0;
}

/* The label kept in the root folder, which is the one other systems show */
static void root_label(struct fatread *f)
{
    uint32_t cluster = f->root;
    for (unsigned steps = 0; steps < 16; steps++) {
        for (uint32_t s = 0; s < f->spc; s++) {
            if (sectors(f, sector_of(f, cluster) + s, f->run, 1)) return;
            for (uint32_t at = 0; at < f->io.sector_size; at += 32) {
                const uint8_t *e = f->run + at;
                if (!e[0]) return;
                if (e[0] != 0xE5 && (e[11] & 0x3F) == 0x08) { set_label(f, e); return; }
            }
        }
        if (follow(f, cluster, &cluster) != 1) return;
    }
}

int fatread_open(struct fatread *f, const struct fatread_io *io, void *buf)
{
    uint32_t ss = io->sector_size;
    if (ss < 512 || ss > FATREAD_SECTOR_MAX || (ss & (ss - 1)) || !io->max_count) return FATREAD_EINVAL;
    __builtin_memset(f, 0, sizeof(*f));
    f->io = *io;
    f->table = buf;
    f->run = (uint8_t *)buf + FATREAD_SECTOR_MAX;
    f->table_at = ~0u;
    int r = sectors(f, 0, f->run, 1);
    if (r) return r;
    const uint8_t *b = f->run;
    uint32_t spc = b[13], reserved = le16(b + 14), nfats = b[16], fat_size = le32(b + 36), total = le32(b + 32);
    /* FAT32 has no fixed root folder and keeps its table size in the 32-bit field */
    if (le16(b + 510) != 0xAA55 || (b[0] != 0xEB && b[0] != 0xE9) || le16(b + 11) != ss || !spc || (spc & (spc - 1))
        || !reserved || !nfats || nfats > 2 || le16(b + 17) || le16(b + 22) || !fat_size || fat_size > (1u << 22)
        || total > io->sectors)
        return FATREAD_EINVAL;
    uint64_t data = reserved + (uint64_t)nfats * fat_size;
    if (data >= total) return FATREAD_EINVAL;
    f->spc = spc;
    f->fat = reserved;
    f->data = (uint32_t)data;
    uint64_t clusters = (total - data) / spc, mapped = (uint64_t)fat_size * (ss / 4) - 2;
    if (clusters > mapped) clusters = mapped;       /* a cluster without a place in the table is not there */
    if (clusters > END_OF_CHAIN - 9) return FATREAD_EINVAL;
    f->clusters = (uint32_t)clusters;
    f->root = le32(b + 44);
    if (!usable(f, f->root)) return FATREAD_EINVAL;
    if (b[66] == 0x29) set_label(f, b + 71);
    if (!__builtin_memcmp(f->label, "NO NAME", 8)) f->label[0] = 0;
    root_label(f);
    f->free = ~0u;
    uint32_t info = 0;                              /* the sector with the count of free clusters */
    if (!sectors(f, 0, f->run, 1)) info = le16(f->run + 48);
    if (info && info < reserved && !sectors(f, info, f->run, 1) && le32(f->run) == 0x41615252
        && le32(f->run + 484) == 0x61417272 && le32(f->run + 488) <= f->clusters)
        f->free = le32(f->run + 488);
    return 0;
}

/* ---- names ---- */
/* The long name in the entries that stand before a short one: UTF-16, the last piece first */
struct long_name { uint16_t unit[20 * 13]; unsigned length; uint8_t sum, next; bool whole; };

static void long_piece(struct long_name *n, const uint8_t *e)
{
    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    unsigned part = e[0] & 0x3F;
    if (e[0] & 0x40) {
        n->next = (uint8_t)part;
        n->sum = e[13];
        n->length = part * 13;
        __builtin_memset(n->unit, 0, sizeof(n->unit));
    }
    n->whole = false;
    if (!part || part > 20 || part != n->next || e[13] != n->sum) { n->next = 0; return; }
    for (unsigned i = 0; i < 13; i++) n->unit[(part - 1) * 13 + i] = (uint16_t)le16(e + at[i]);
    n->next--;
    n->whole = !n->next;
}

/* UTF-16 to UTF-8. False: no name that a path can hold (too long, a separator, a control character, a
 * surrogate without its other half). */
static bool utf8_name(const struct long_name *n, char *out)
{
    unsigned o = 0;
    for (unsigned i = 0; i < n->length && n->unit[i]; i++) {
        uint32_t c = n->unit[i];
        if (c >= 0xD800 && c < 0xE000) {
            if (c >= 0xDC00 || i + 1 >= n->length || n->unit[i + 1] < 0xDC00 || n->unit[i + 1] >= 0xE000) return false;
            c = 0x10000 + ((c - 0xD800) << 10) + (n->unit[++i] - 0xDC00);
        }
        if (c < 32 || c == 127 || c == '/') return false;
        unsigned bytes = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (o + bytes >= FATREAD_NAME_CAP) return false;
        if (bytes == 1) { out[o++] = (char)c; continue; }
        out[o++] = (char)((0xF00u >> bytes) | c >> (6 * (bytes - 1)));
        for (unsigned k = bytes - 1; k; k--) out[o++] = (char)(0x80 | (c >> (6 * (k - 1)) & 0x3F));
    }
    out[o] = 0;
    return o != 0;
}

/* The 8.3 name. Bytes above ASCII depend on a code page the volume does not name: shown as '_'. */
static void short_name(const uint8_t *e, char *out)
{
    unsigned o = 0;
    for (unsigned i = 0; i < 11; i++) {
        if (i == 8 && e[8] != ' ') out[o++] = '.';
        uint8_t c = e[i];
        if (c == ' ') continue;
        if ((e[12] & (i < 8 ? 0x08 : 0x10)) && c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);     /* kept in lower case */
        out[o++] = c > 32 && c < 127 && c != '/' ? (char)c : '_';
    }
    out[o] = 0;
}

static bool dots(const char *s) { return s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2])); }

static int64_t unix_time(uint32_t date, uint32_t time)
{
    int year = 1980 + (int)(date >> 9), month = date >> 5 & 15, day = date & 31;
    if (!date || month < 1 || month > 12 || day < 1) return 0;
    year -= month <= 2;
    unsigned era = (unsigned)year / 400, yoe = (unsigned)year - era * 400;
    unsigned doy = (153u * (unsigned)(month > 2 ? month - 3 : month + 9) + 2) / 5 + (unsigned)day - 1;
    int64_t days = (int64_t)era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return days * 86400 + (time >> 11) * 3600 + (time >> 5 & 63) * 60 + (time & 31) * 2;
}

/* ---- folders ---- */
void fatread_root(const struct fatread *f, struct fatread_node *out)
{
    *out = (struct fatread_node){ .id = 1, .cluster = f->root, .dir = true };
}

void fatread_rewind(struct fatread_dir *d, const struct fatread_node *folder)
{
    *d = (struct fatread_dir){ .first = folder->cluster, .cluster = folder->cluster };
}

/* The next 32 bytes of the folder: 1 with e, 0 at the end, or an error */
static int raw_next(struct fatread *f, struct fatread_dir *d, uint8_t *e)
{
    uint32_t ss = f->io.sector_size, size = f->spc * ss;
    if (!usable(f, d->cluster)) return 0;
    if (d->at == size) {
        if ((uint64_t)(d->clusters + 1) * size >= DIR_CLUSTERS_BYTES) return FATREAD_EIO;     /* or a loop */
        uint32_t next;
        int r = follow(f, d->cluster, &next);
        if (r <= 0) return r;
        d->cluster = next;
        d->clusters++;
        d->at = 0;
    }
    int r = sectors(f, sector_of(f, d->cluster) + d->at / ss, f->run, 1);
    if (r) return r;
    __builtin_memcpy(e, f->run + d->at % ss, 32);
    d->at += 32;
    d->index++;
    return e[0] ? 1 : 0;
}

int fatread_next(struct fatread *f, struct fatread_dir *d, char *name, struct fatread_node *node)
{
    struct long_name lng;
    lng.whole = false;
    lng.next = 0;
    for (;;) {
        uint8_t e[32];
        int r = raw_next(f, d, e);
        if (r <= 0) return r;
        if (e[0] == 0xE5) { lng.whole = false; lng.next = 0; continue; }
        if ((e[11] & 0x3F) == 0x0F) { long_piece(&lng, e); continue; }
        bool whole = lng.whole;
        lng.whole = false;
        lng.next = 0;
        if (e[11] & 0x08) continue;                 /* the label */
        uint8_t sum = 0;
        for (unsigned i = 0; i < 11; i++) sum = (uint8_t)((sum >> 1 | sum << 7) + e[i]);
        if (!whole || sum != lng.sum) {
            if (e[0] == 0x05) e[0] = 0xE5;
            short_name(e, name);
        } else if (!utf8_name(&lng, name)) {
            continue;
        }
        if (!name[0] || dots(name)) continue;
        uint32_t cluster = le16(e + 20) << 16 | le16(e + 26);
        bool dir = e[11] & 0x10;
        if (cluster && !usable(f, cluster)) continue;
        if (dir && !cluster) continue;              /* a folder without content */
        *node = (struct fatread_node){ .id = (uint64_t)d->first << 17 | d->index, .cluster = cluster,
                                       .size = dir ? 0 : le32(e + 28), .dir = dir,
                                       .mtime = unix_time(le16(e + 24), le16(e + 22)) };
        return 1;
    }
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static bool same_name(const char *a, const char *part, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!a[i] || lower(a[i]) != lower(part[i])) return false;
    return !a[n];
}

int fatread_lookup(struct fatread *f, const char *path, struct fatread_node *out)
{
    fatread_root(f, out);
    while (*path) {
        if (*path == '/') { path++; continue; }
        size_t n = 0;
        while (path[n] && path[n] != '/') n++;
        if (!out->dir) return FATREAD_ENOTDIR;
        struct fatread_dir d;
        fatread_rewind(&d, out);
        char name[FATREAD_NAME_CAP];
        int r;
        do r = fatread_next(f, &d, name, out);
        while (r == 1 && !same_name(name, path, n));
        if (r != 1) return r ? r : FATREAD_ENOENT;
        path += n;
    }
    return 0;
}

/* ---- files ---- */
void fatread_start(struct fatread_file *h, const struct fatread_node *node)
{
    *h = (struct fatread_file){ .first = node->cluster, .size = node->size, .cluster = node->cluster };
}

/* Moves h to cluster number `index` of the file. Bounded by the size, so a chain that loops ends too. */
static int seek_cluster(struct fatread *f, struct fatread_file *h, uint32_t index)
{
    if (index < h->index || !usable(f, h->cluster)) { h->cluster = h->first; h->index = 0; }
    if (!usable(f, h->cluster)) return FATREAD_EIO;
    while (h->index < index) {
        uint32_t next;
        int r = follow(f, h->cluster, &next);
        if (r <= 0) return r ? r : FATREAD_EIO;     /* the chain ends before the size does */
        h->cluster = next;
        h->index++;
    }
    return 0;
}

int fatread_read(struct fatread *f, struct fatread_file *h, uint64_t off, void *buf, uint32_t n)
{
    if (off >= h->size) return 0;
    if (n > h->size - off) n = (uint32_t)(h->size - off);
    if (n > INT32_MAX) n = INT32_MAX;
    uint32_t ss = f->io.sector_size, size = f->spc * ss, done = 0;
    while (done < n) {
        uint64_t pos = off + done;
        int r = seek_cluster(f, h, (uint32_t)(pos / size));
        if (r) return r;
        uint32_t in = (uint32_t)(pos % size), skip = in % ss;
        uint64_t first = sector_of(f, h->cluster) + in / ss;
        uint32_t want = (skip + (n - done) + ss - 1) / ss, left = f->spc - in / ss, most = run_sectors(f);
        uint32_t count = want < left ? want : left;
        /* clusters that lie one after another are read in one call */
        struct fatread_file look = *h;
        while (count < want && count < most && count == left) {
            uint32_t next;
            r = follow(f, look.cluster, &next);
            if (r < 0) return r;
            if (!r || next != look.cluster + 1) break;
            look.cluster = next;
            left += f->spc;
            count = want < left ? want : left;
        }
        if (count > most) count = most;
        r = sectors(f, first, f->run, count);
        if (r) return r;
        uint32_t got = count * ss - skip;
        if (got > n - done) got = n - done;
        __builtin_memcpy((uint8_t *)buf + done, f->run + skip, got);
        done += got;
    }
    return (int)done;
}
