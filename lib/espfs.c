/* A fresh FAT32 system partition (include/espfs.h). Folders take one cluster each; every file is one run of
 * clusters, so the allocation table follows from a short list of runs. */
#include "espfs.h"

#define SECTOR        512u
#define RESERVED      32u
#define NFATS         2u
#define PER_SECTOR    (SECTOR / 4)          /* entries of the table in one sector */
#define MIN_CLUSTERS  65525u                /* fewer and the volume is not FAT32 */
#define MAX_CLUSTERS  (1u << 22)            /* one sector per cluster: up to 2 GB */
#define DIRS_MAX      8
#define EOC           0x0FFFFFFFu
#define ENOSPC_       (-28)
#define EINVAL_       (-22)

struct run { uint32_t first, count; };
struct dir { char path[24]; uint32_t cluster; };

struct plan {
    struct dir dir[DIRS_MAX];               /* dir[0] is the root */
    unsigned ndirs;
    struct run run[DIRS_MAX + ESPFS_FILES_MAX];
    unsigned nruns;
    uint32_t next, clusters, fat_sectors, data;
};

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

static unsigned length(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }

/* "NAME.EXT" of 'len' bytes as the 11 bytes of a folder entry */
static bool name83(const char *s, unsigned len, uint8_t out[11])
{
    unsigned i = 0, o = 0;
    __builtin_memset(out, ' ', 11);
    for (; i < len && s[i] != '.'; i++) {
        if (o == 8) return false;
        out[o++] = (uint8_t)s[i];
    }
    if (!o) return false;
    if (i < len) {
        if (len - i - 1 < 1 || len - i - 1 > 3) return false;
        for (unsigned k = 8; ++i < len; k++) out[k] = (uint8_t)s[i];
    }
    for (unsigned k = 0; k < 11; k++) {
        uint8_t c = out[k];
        if (c != ' ' && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && c != '_' && c != '-') return false;
    }
    return true;
}

static bool alloc(struct plan *p, uint32_t clusters, uint32_t *first)
{
    if (clusters > p->clusters + 2 - p->next || p->nruns == DIRS_MAX + ESPFS_FILES_MAX) return false;
    *first = p->next;
    p->run[p->nruns++] = (struct run){ p->next, clusters };
    p->next += clusters;
    return true;
}

static int find_dir(const struct plan *p, const char *path, unsigned len)
{
    for (unsigned i = 0; i < p->ndirs; i++)
        if (length(p->dir[i].path) == len && !__builtin_memcmp(p->dir[i].path, path, len)) return (int)i;
    return -1;
}

/* The bytes of path before its last '/', 0 without one */
static unsigned parent_len(const char *path, unsigned len)
{
    while (len && path[--len] != '/') { }
    return len;
}

/* The folder path[0..len) and the ones above it */
static int add_dir(struct plan *p, const char *path, unsigned len)
{
    if (find_dir(p, path, len) >= 0) return 0;
    if (len >= sizeof(p->dir[0].path) || p->ndirs == DIRS_MAX) return EINVAL_;
    int r = add_dir(p, path, parent_len(path, len));
    if (r) return r;
    struct dir *d = &p->dir[p->ndirs];
    __builtin_memcpy(d->path, path, len);
    d->path[len] = 0;
    if (!alloc(p, 1, &d->cluster)) return ENOSPC_;
    p->ndirs++;
    return 0;
}

static void entry(uint8_t *e, const uint8_t name[11], uint8_t attr, uint32_t cluster, uint32_t size)
{
    __builtin_memset(e, 0, 32);
    __builtin_memcpy(e, name, 11);
    e[11] = attr;
    put16(e + 16, 0x21); put16(e + 18, 0x21); put16(e + 24, 0x21);      /* 1 January 1980 */
    put16(e + 20, cluster >> 16);
    put16(e + 26, cluster);
    put32(e + 28, size);
}

static int write_dir(const struct gpt_io *io, uint64_t first, const struct plan *p, unsigned d,
                     const struct espfs_file *files, const uint32_t *start, unsigned nfiles, uint8_t *buf)
{
    static const uint8_t dot[12] = ".          ", dotdot[12] = "..         ";
    const char *path = p->dir[d].path;
    unsigned len = length(path), n = 0;
    __builtin_memset(buf, 0, SECTOR);
    if (d) {
        int up = find_dir(p, path, parent_len(path, len));
        entry(buf, dot, 0x10, p->dir[d].cluster, 0);
        entry(buf + 32, dotdot, 0x10, up > 0 ? p->dir[up].cluster : 0, 0);      /* the root is written as 0 */
        n = 2;
    }
    uint8_t name[11];
    for (unsigned i = 1; i < p->ndirs; i++) {
        const char *sub = p->dir[i].path;
        unsigned slen = length(sub), plen = parent_len(sub, slen);
        if (plen != len || __builtin_memcmp(sub, path, len)) continue;
        unsigned at = plen ? plen + 1 : 0;
        if (!name83(sub + at, slen - at, name) || n == SECTOR / 32) return EINVAL_;
        entry(buf + 32 * n++, name, 0x10, p->dir[i].cluster, 0);
    }
    for (unsigned i = 0; i < nfiles; i++) {
        const char *f = files[i].path;
        unsigned flen = length(f), plen = parent_len(f, flen);
        if (plen != len || __builtin_memcmp(f, path, len)) continue;
        unsigned at = plen ? plen + 1 : 0;
        if (!name83(f + at, flen - at, name) || n == SECTOR / 32) return EINVAL_;
        entry(buf + 32 * n++, name, 0x20, files[i].size ? start[i] : 0, files[i].size);
    }
    return io->write(io->ctx, first + p->data + p->dir[d].cluster - 2, buf, 1);
}

static uint32_t table_entry(const struct plan *p, uint32_t cluster)
{
    if (cluster == 0) return 0x0FFFFFF8u;
    if (cluster == 1) return EOC;
    for (unsigned i = 0; i < p->nruns; i++) {
        uint32_t last = p->run[i].first + p->run[i].count - 1;
        if (cluster >= p->run[i].first && cluster <= last) return cluster == last ? EOC : cluster + 1;
    }
    return 0;
}

static int write_tables(const struct gpt_io *io, uint64_t first, const struct plan *p, uint8_t *buf)
{
    uint32_t chunk = ESPFS_BUF / SECTOR;
    for (uint32_t s = 0; s < p->fat_sectors; s += chunk) {
        uint32_t n = p->fat_sectors - s < chunk ? p->fat_sectors - s : chunk;
        for (uint32_t i = 0; i < n * PER_SECTOR; i++) put32(buf + 4 * i, table_entry(p, s * PER_SECTOR + i));
        for (unsigned f = 0; f < NFATS; f++) {
            int r = io->write(io->ctx, first + RESERVED + (uint64_t)f * p->fat_sectors + s, buf, n);
            if (r) return r;
        }
    }
    return 0;
}

static int write_file(const struct gpt_io *io, uint64_t first, const struct plan *p, const struct espfs_file *f,
                      uint32_t cluster, uint8_t *buf)
{
    for (uint32_t at = 0; at < f->size; at += ESPFS_BUF) {
        uint32_t len = f->size - at < ESPFS_BUF ? f->size - at : ESPFS_BUF;
        uint32_t n = (len + SECTOR - 1) / SECTOR;
        __builtin_memset(buf, 0, n * SECTOR);
        int r = f->read ? f->read(f->ctx, at, buf, len) : 0;
        if (!r) r = io->write(io->ctx, first + p->data + (cluster - 2) + at / SECTOR, buf, n);
        if (r) return r;
    }
    return 0;
}

static int write_boot(const struct gpt_io *io, uint64_t first, uint64_t sectors, const struct plan *p,
                      uint32_t serial, uint8_t *buf)
{
    static const uint8_t jump[3] = { 0xeb, 0x58, 0x90 };
    __builtin_memset(buf, 0, 2 * SECTOR);
    __builtin_memcpy(buf, jump, 3);
    __builtin_memcpy(buf + 3, "c3os    ", 8);
    put16(buf + 11, SECTOR); buf[13] = 1; put16(buf + 14, RESERVED); buf[16] = NFATS;
    buf[21] = 0xF8; put16(buf + 24, 63); put16(buf + 26, 255);
    put32(buf + 28, (uint32_t)first); put32(buf + 32, (uint32_t)sectors); put32(buf + 36, p->fat_sectors);
    put32(buf + 44, p->dir[0].cluster); put16(buf + 48, 1); put16(buf + 50, 6);
    buf[64] = 0x80; buf[66] = 0x29; put32(buf + 67, serial);
    __builtin_memcpy(buf + 71, "EFI SYSTEM FAT32   ", 19);
    put16(buf + 510, 0xAA55);
    uint8_t *info = buf + SECTOR;
    __builtin_memcpy(info, "RRaA", 4);
    __builtin_memcpy(info + 484, "rrAa", 4);
    put32(info + 488, p->clusters - (p->next - 2));
    put32(info + 492, p->next);
    put16(info + 510, 0xAA55);
    int r = io->write(io->ctx, first + 6, buf, 2);          /* the copy, then the one that counts */
    return r ? r : io->write(io->ctx, first, buf, 2);
}

/* Where the folders and files of a volume of 'sectors' lie: the same every time for the same list */
static int make_plan(struct plan *p, uint32_t *start, uint64_t sectors, const struct espfs_file *files, unsigned nfiles)
{
    if (!nfiles || nfiles > ESPFS_FILES_MAX || sectors > MAX_CLUSTERS || sectors < MIN_CLUSTERS) return EINVAL_;
    *p = (struct plan){ .ndirs = 1, .next = 2 };
    p->fat_sectors = (uint32_t)((sectors - RESERVED) * 4 / (SECTOR + 4 * NFATS) + 1);
    p->data = RESERVED + NFATS * p->fat_sectors;
    p->clusters = (uint32_t)sectors - p->data;
    if (p->clusters < MIN_CLUSTERS) return EINVAL_;
    if (!alloc(p, 1, &p->dir[0].cluster)) return ENOSPC_;
    for (unsigned i = 0; i < nfiles; i++) {
        unsigned len = length(files[i].path);
        int r = add_dir(p, files[i].path, parent_len(files[i].path, len));
        if (r) return r;
    }
    for (unsigned i = 0; i < nfiles; i++) {
        start[i] = 0;
        if (files[i].size && !alloc(p, (uint32_t)(((uint64_t)files[i].size + SECTOR - 1) / SECTOR), &start[i]))
            return ENOSPC_;
    }
    return 0;
}

int espfs_write(const struct gpt_io *io, uint64_t first, uint64_t sectors, const struct espfs_file *files,
                unsigned nfiles, uint32_t serial, void *work)
{
    uint8_t *buf = work;
    if (io->sector_size != SECTOR || first > 0xffffffffu || first >= io->sectors || sectors > io->sectors - first)
        return EINVAL_;
    struct plan p;
    uint32_t start[ESPFS_FILES_MAX];
    int planned = make_plan(&p, start, sectors, files, nfiles);
    if (planned) return planned;

    /* The boot sector last: a volume cut short by a power failure is not taken for a volume. */
    __builtin_memset(buf, 0, ESPFS_BUF);
    int r = io->write(io->ctx, first, buf, 1);
    for (uint32_t s = 1; !r && s < RESERVED; s++) r = io->write(io->ctx, first + s, buf, 1);
    if (!r) r = write_tables(io, first, &p, buf);
    for (unsigned d = 0; !r && d < p.ndirs; d++) r = write_dir(io, first, &p, d, files, start, nfiles, buf);
    for (unsigned i = 0; !r && i < nfiles; i++) r = write_file(io, first, &p, &files[i], start[i], buf);
    return r ? r : write_boot(io, first, sectors, &p, serial, buf);
}

/* A drive whose write() reads back instead and compares */
struct compare {
    const struct gpt_io *io;
    uint8_t *got;                           /* ESPFS_BUF bytes: no write is longer */
};

static int compare_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    const struct compare *c = ctx;
    if (count > ESPFS_BUF / SECTOR || c->io->read(c->io->ctx, lba, c->got, count)) return -5;
    return __builtin_memcmp(buf, c->got, (size_t)count * SECTOR) ? -5 : 0;
}

/* Everything espfs_write() left there is made again and compared: the boot sector and its copy, the reserved
 * sectors, both tables, the folders and the files */
int espfs_check(const struct gpt_io *io, uint64_t first, uint64_t sectors, const struct espfs_file *files,
                unsigned nfiles, uint32_t serial, void *work)
{
    uint8_t *buf = work;
    struct plan p;
    uint32_t start[ESPFS_FILES_MAX];
    int r = make_plan(&p, start, sectors, files, nfiles);
    if (r) return r;
    struct compare c = { io, buf + ESPFS_BUF };
    struct gpt_io again = { .write = compare_write, .ctx = &c, .sector_size = SECTOR, .sectors = io->sectors };
    __builtin_memset(buf, 0, SECTOR);
    for (uint32_t s = 2; !r && s < RESERVED; s++)
        if (s != 6 && s != 7) r = compare_write(&c, first + s, buf, 1);
    if (!r) r = write_tables(&again, first, &p, buf);
    for (unsigned d = 0; !r && d < p.ndirs; d++) r = write_dir(&again, first, &p, d, files, start, nfiles, buf);
    for (unsigned i = 0; !r && i < nfiles; i++) r = write_file(&again, first, &p, &files[i], start[i], buf);
    return r ? r : write_boot(&again, first, sectors, &p, serial, buf);
}
