/* What is on a disk (include/diskscan.h). */
#include "diskscan.h"

/* GUIDs as they lie on the disk: the first three groups of the text form are little endian */
#define GUID(a, b, c, d, e) { (a) & 255, (a) >> 8 & 255, (a) >> 16 & 255, (a) >> 24 & 255, (b) & 255, (b) >> 8, \
    (c) & 255, (c) >> 8, (d) >> 8, (d) & 255, (e) >> 40 & 255, (e) >> 32 & 255, (e) >> 24 & 255, (e) >> 16 & 255, \
    (e) >> 8 & 255, (e) & 255 }

static const struct { uint8_t guid[16]; uint8_t kind; } types[] = {
    { GUID(0xC12A7328u, 0xF81F, 0x11D2, 0xBA4B, 0x00A0C93EC93Bull), KIND_ESP },
    { GUID(0xE3C9E316u, 0x0B5C, 0x4DB8, 0x817D, 0xF92DF00215AEull), KIND_MS_RESERVED },
    { GUID(0xEBD0A0A2u, 0xB9E5, 0x4433, 0x87C0, 0x68B6B72699C7ull), KIND_MS_DATA },
    { GUID(0xDE94BBA4u, 0x06D1, 0x4D40, 0xA16A, 0xBFD50179D6ACull), KIND_MS_RECOVERY },
    { GUID(0x5808C8AAu, 0x7E8F, 0x42E0, 0x85D2, 0xE1E90434CFB3ull), KIND_MS_DYNAMIC },   /* LDM metadata */
    { GUID(0xAF9B60A0u, 0x1431, 0x4F62, 0xBC68, 0x3311714A69ADull), KIND_MS_DYNAMIC },   /* LDM data */
    { GUID(0xE75CAF8Fu, 0xF680, 0x4CEE, 0xAFA3, 0xB001E56EFC2Dull), KIND_MS_DYNAMIC },   /* Storage Spaces */
    { GUID(0x0FC63DAFu, 0x8483, 0x4772, 0x8E79, 0x3D69D8477DE4ull), KIND_LINUX },
    { GUID(0x4F68BCE3u, 0xE8CD, 0x4DB1, 0x96E7, 0xFBCAF984B709ull), KIND_LINUX },        /* root, x86-64 */
    { GUID(0x933AC7E1u, 0x2EB4, 0x4F13, 0xB844, 0x0E14E2AEF915ull), KIND_LINUX },        /* /home */
    { GUID(0xBC13C2FFu, 0x59E6, 0x4262, 0xA352, 0xB275FD6F7172ull), KIND_LINUX },        /* extended boot loader */
    { GUID(0xE6D6D379u, 0xF507, 0x44C2, 0xA23C, 0x238F2A3DF928ull), KIND_LINUX },        /* LVM */
    { GUID(0xA19D880Fu, 0x05FC, 0x4D3B, 0xA006, 0x743F0F84911Eull), KIND_LINUX },        /* RAID */
    { GUID(0xCA7D7CCBu, 0x63ED, 0x4C53, 0x861C, 0x1742536059CCull), KIND_LINUX },        /* LUKS */
    { GUID(0x0657FD6Du, 0xA4AB, 0x43C4, 0x84E5, 0x0933C84B4F4Full), KIND_LINUX_SWAP },
    { GUID(0x44B6B2ADu, 0x248E, 0x46B3, 0xA85B, 0x3A7E77DECAE0ull), KIND_MEOOS },        /* a SenFS volume */
    { GUID(0x48465300u, 0x0000, 0x11AA, 0xAA11, 0x00306543ECACull), KIND_OTHER_OS },     /* Apple HFS+ */
    { GUID(0x7C3457EFu, 0x0000, 0x11AA, 0xAA11, 0x00306543ECACull), KIND_OTHER_OS },     /* APFS */
    { GUID(0x426F6F74u, 0x0000, 0x11AA, 0xAA11, 0x00306543ECACull), KIND_OTHER_OS },     /* Apple boot */
    { GUID(0x53746F72u, 0x6167, 0x11AA, 0xAA11, 0x00306543ECACull), KIND_OTHER_OS },     /* Core Storage */
    { GUID(0x52414944u, 0x0000, 0x11AA, 0xAA11, 0x00306543ECACull), KIND_OTHER_OS },     /* Apple RAID */
    { GUID(0x83BD6B9Du, 0x7F41, 0x11DC, 0xBE0B, 0x001560B84F0Full), KIND_OTHER_OS },     /* FreeBSD boot */
    { GUID(0x516E7CB4u, 0x6ECF, 0x11D6, 0x8FF8, 0x00022D09712Bull), KIND_OTHER_OS },     /* FreeBSD data */
    { GUID(0x516E7CB5u, 0x6ECF, 0x11D6, 0x8FF8, 0x00022D09712Bull), KIND_OTHER_OS },     /* FreeBSD swap */
    { GUID(0x516E7CB6u, 0x6ECF, 0x11D6, 0x8FF8, 0x00022D09712Bull), KIND_OTHER_OS },     /* FreeBSD UFS */
    { GUID(0x516E7CBAu, 0x6ECF, 0x11D6, 0x8FF8, 0x00022D09712Bull), KIND_OTHER_OS },     /* FreeBSD ZFS */
    { GUID(0x6A898CC3u, 0x1DD2, 0x11B2, 0x99A6, 0x080020736631ull), KIND_OTHER_OS },     /* Solaris, ZFS */
    { GUID(0x18443B15u, 0x07AB, 0x4DAE, 0x8991, 0xEE8E8C72FF56ull), KIND_MEOOS_SYSTEM }, /* the stick's data */
    { GUID(0xC7BF1400u, 0x0DB5, 0x412F, 0xAF09, 0x97A091C39994ull), KIND_MEOOS_SYSTEM }, /* the stick's reserve */
    { GUID(0x281585A5u, 0xAC44, 0x4045, 0x90FA, 0x511938267E38ull), KIND_MEOOS_SYSTEM }, /* installed: boot state */
    { GUID(0x955F9242u, 0x57D5, 0x4229, 0xBD7C, 0x461DCB72A1FBull), KIND_MEOOS_SYSTEM }, /* installed: a system slot */
    { GUID(0xAF175F0Bu, 0x8E86, 0x400D, 0x8CF6, 0x0B3901516B9Full), KIND_MEOOS_SYSTEM }, /* installed: swap */
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static bool same(const uint8_t *a, const void *b, unsigned n) { return !__builtin_memcmp(a, b, n); }

static enum scan_kind gpt_kind(const uint8_t type[16])
{
    for (unsigned i = 0; i < sizeof(types) / sizeof(*types); i++)
        if (same(type, types[i].guid, 16)) return (enum scan_kind)types[i].kind;
    return KIND_OTHER;
}

static enum scan_kind mbr_kind(uint8_t type)
{
    switch (type) {
    case 0xEF: return KIND_ESP;
    case 0x07: return KIND_MS_DATA;                 /* NTFS or exFAT */
    case 0x27: return KIND_MS_RECOVERY;
    case 0x42: return KIND_MS_DYNAMIC;
    case 0x82: return KIND_LINUX_SWAP;
    case 0x83: case 0x8E: case 0xFD: return KIND_LINUX;
    case 0x05: case 0x0F: case 0x85: return KIND_EXTENDED;
    case 0xA5: case 0xA6: case 0xA9: case 0xAF: return KIND_OTHER_OS;    /* BSD, Apple */
    default:   return KIND_OTHER;
    }
}

/* One sector. False, and the disk locked, when it cannot be read. */
static bool sector(const struct gpt_io *io, struct disk_scan *s, uint64_t lba, uint8_t *buf)
{
    if (lba >= io->sectors || io->read(io->ctx, lba, buf, 1)) {
        s->locks |= LOCK_UNREADABLE;
        return false;
    }
    return true;
}

/* The identifiers BitLocker leaves in a boot sector, BitLocker To Go (which looks like FAT) included */
static bool bitlocker(const uint8_t *b)
{
    static const uint8_t id[2][16] = {
        { 0x3b, 0xd6, 0x67, 0x49, 0x29, 0x2e, 0xd8, 0x4a, 0x83, 0x99, 0xf6, 0xa3, 0x39, 0xe3, 0xd0, 0x01 },
        { 0x3b, 0x4d, 0xa8, 0x92, 0x80, 0xdd, 0x0e, 0x4d, 0x9e, 0x4e, 0xb1, 0xe3, 0x28, 0x4e, 0xae, 0xd8 },
    };
    for (unsigned i = 0; i + 16 <= 512; i++)
        if (same(b + i, id[0], 16) || same(b + i, id[1], 16)) return true;
    return same(b + 3, "-FVE-FS-", 8);
}

static bool fat_boot_sector(const uint8_t *b)
{
    return b[510] == 0x55 && b[511] == 0xAA && (same(b + 54, "FAT", 3) || same(b + 82, "FAT32", 5));
}

/* The file system that starts at sector 'first' of a range of 'count' sectors */
static enum scan_fs probe_fs(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count, uint8_t *buf)
{
    uint32_t ss = io->sector_size;
    if (!sector(io, s, first, buf)) return FS_UNKNOWN;
    if (bitlocker(buf)) return FS_BITLOCKER;
    if (same(buf + 3, "NTFS    ", 8)) return FS_NTFS;
    if (same(buf + 3, "ReFS\0\0\0\0", 8)) return FS_REFS;
    if (same(buf + 3, "EXFAT   ", 8)) return FS_EXFAT;
    if (same(buf, "LUKS\xba\xbe", 6)) return FS_LUKS;
    if (same(buf, "XFSB", 4)) return FS_XFS;
    if (fat_boot_sector(buf)) return FS_FAT;
    bool zero = true;
    for (uint32_t i = 0; i < ss; i++) zero &= !buf[i];
    uint64_t at = 1024 / ss;                        /* the ext superblock: byte 1024, magic at 56 */
    if (at < count && sector(io, s, first + at, buf) && le16(buf + 1024 % ss + 56) == 0xEF53) return FS_EXT;
    at = 65536 / ss;                                /* the btrfs superblock: byte 65536, magic at 64 */
    if (at < count && sector(io, s, first + at, buf) && same(buf + 64, "_BHRfS_M", 8)) return FS_BTRFS;
    return zero ? FS_EMPTY_START : FS_UNKNOWN;
}

/* A member of a RAID set keeps its description near the end of the disk, or at the start (Linux md 1.1
 * and 1.2), where no partition table shows it. */
static bool raid_member(const struct gpt_io *io, struct disk_scan *s, uint8_t *buf)
{
    uint64_t n = io->sectors, k = 512 / io->sector_size ? 512 / io->sector_size : 1;
    uint32_t per4k = 4096 / io->sector_size;
    static const uint8_t md[4] = { 0xfc, 0x4e, 0x2b, 0xa9 }, ddf[4] = { 0xde, 0x11, 0xde, 0x11 };
    if (n < 64 * k) return false;
    if (sector(io, s, n - 2, buf) && same(buf, "Intel Raid ISM Cfg Sig. ", 24)) return true;
    if (sector(io, s, n - 1, buf) && same(buf, ddf, 4)) return true;
    const uint64_t at[] = { 0, per4k,                                  /* md 1.1, 1.2 */
                            (n - 2 * per4k) & ~(uint64_t)(per4k - 1),  /* md 1.0: 8 KB before the end */
                            (n & ~(uint64_t)(16 * per4k - 1)) - 16 * per4k };    /* md 0.90: a 64 KB block */
    for (unsigned i = 0; i < 4; i++)
        if (at[i] < n && sector(io, s, at[i], buf) && same(buf, md, 4)) return true;
    return false;
}

/* ---- just enough FAT to see what an EFI system partition holds. Everything that is not as expected makes the
 * walk incomplete, which counts against using the disk. ---- */
#define FAT_DEPTH_MAX    8              /* folders inside folders */
#define FAT_ENTRIES_MAX  8192u          /* entries looked at in all folders, against loops */
#define FAT_PATH_MAX     96

struct fat {
    uint64_t first, count;                  /* the partition */
    uint32_t fats, root, data;              /* sectors from its start */
    uint32_t spc, root_sectors, root_cluster, clusters;
    bool wide;                              /* FAT32 (else FAT16) */
};

/* Where the walk is in one folder; cluster 0: the fixed root folder of FAT16 */
struct fat_pos { uint32_t cluster, sector, at, steps, path; };

static bool fat_open(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count, struct fat *f,
                     uint8_t *buf)
{
    uint32_t ss = io->sector_size;
    if (!sector(io, s, first, buf) || le16(buf + 11) != ss) return false;
    *f = (struct fat){ .first = first, .count = count, .spc = buf[13] };
    uint32_t reserved = le16(buf + 14), nfats = buf[16], entries = le16(buf + 17);
    uint32_t fat_size = le16(buf + 22) ? le16(buf + 22) : le32(buf + 36);
    uint64_t total = le16(buf + 19) ? le16(buf + 19) : le32(buf + 32);
    if (!f->spc || (f->spc & (f->spc - 1)) || !reserved || !nfats || nfats > 2 || !fat_size || fat_size > (1u << 22)) return false;
    f->fats = reserved;
    f->root = reserved + nfats * fat_size;
    f->root_sectors = (entries * 32 + ss - 1) / ss;
    f->data = f->root + f->root_sectors;
    if (total > count || f->data >= total) return false;
    f->clusters = (uint32_t)((total - f->data) / f->spc);
    f->wide = entries == 0;
    f->root_cluster = f->wide ? le32(buf + 44) : 0;
    return true;
}

/* The next entry of the folder at *p, copied to e. 1: there is one, 0: the folder ends, -1: not understood */
static int fat_next(const struct gpt_io *io, struct disk_scan *s, const struct fat *f, struct fat_pos *p, uint8_t *e,
                    uint8_t *buf)
{
    uint32_t ss = io->sector_size;
    for (;;) {
        if (p->at == ss) { p->at = 0; p->sector++; }
        uint64_t lba;
        if (!p->cluster) {
            if (p->sector >= f->root_sectors) return 0;
            lba = f->root + p->sector;
        } else {
            if (p->cluster < 2 || p->cluster - 2 >= f->clusters) return -1;
            if (p->sector == f->spc) {                  /* on to the folder's next cluster */
                uint32_t esize = f->wide ? 4 : 2, off = p->cluster * esize;
                if (!sector(io, s, f->first + f->fats + off / ss, buf)) return -1;
                uint32_t next = f->wide ? le32(buf + off % ss) & 0x0FFFFFFF : le16(buf + off % ss);
                if (next >= (f->wide ? 0x0FFFFFF8u : 0xFFF8u)) return 0;
                if (next < 2) return -1;
                if (++p->steps > 256) return -1;
                p->cluster = next;
                p->sector = 0;
                continue;
            }
            lba = f->data + (uint64_t)(p->cluster - 2) * f->spc + p->sector;
        }
        if (lba >= f->count || !sector(io, s, f->first + lba, buf)) return -1;
        __builtin_memcpy(e, buf + p->at, 32);
        p->at += 32;
        return e[0] ? 1 : 0;
    }
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static bool name_is(const char *a, const char *b)
{
    while (*a && lower(*a) == *b) a++, b++;
    return !*a && !*b;
}

static bool efi_file(const char *name)
{
    unsigned n = 0;
    while (name[n]) n++;
    return n > 4 && name_is(name + n - 4, ".efi");
}

/* The long name kept in the entries before a short one, else the short one */
struct fat_name { char text[64]; uint8_t sum, next; bool whole; };

static void fat_long(struct fat_name *n, const uint8_t *e)
{
    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    unsigned part = e[0] & 0x3F;
    if (e[0] & 0x40) { n->next = (uint8_t)part; n->sum = e[13]; n->whole = false; __builtin_memset(n->text, 0, sizeof(n->text)); }
    if (!part || part != n->next || e[13] != n->sum) { n->next = 0; return; }
    for (unsigned i = 0; i < 13; i++) {
        unsigned pos = (part - 1) * 13 + i, c = le16(e + at[i]);
        if (c && c != 0xFFFF && pos + 1 < sizeof(n->text)) n->text[pos] = c >= 32 && c < 127 && c != '/' ? (char)c : '?';
    }
    n->next--;
    n->whole = !n->next;
}

static void fat_short(struct fat_name *n, const uint8_t *e)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11; i++) sum = (uint8_t)((sum >> 1 | sum << 7) + e[i]);
    if (n->whole && sum == n->sum && n->text[0]) return;
    unsigned o = 0;
    for (unsigned i = 0; i < 8 && e[i] != ' '; i++) n->text[o++] = e[i] >= 32 && e[i] < 127 ? (char)e[i] : '?';
    if (e[8] != ' ') n->text[o++] = '.';
    for (unsigned i = 8; i < 11 && e[i] != ' '; i++) n->text[o++] = e[i] >= 32 && e[i] < 127 ? (char)e[i] : '?';
    n->text[o] = 0;
}

/* Every folder of the partition. fn (NULL: none) hears the top entries, the loaders and the BCDs. */
static bool fat_walk(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count,
                     struct scan_esp *esp, scan_name_fn fn, void *ctx, uint8_t *buf)
{
    struct fat f;
    __builtin_memset(esp, 0, sizeof(*esp));
    if (!fat_open(io, s, first, count, &f, buf)) return false;
    struct fat_pos at[FAT_DEPTH_MAX] = { { .cluster = f.root_cluster } };
    char path[FAT_PATH_MAX];
    struct fat_name name = { .next = 0 };
    unsigned depth = 0, seen = 0;
    bool complete = true;
    for (;;) {
        uint8_t e[32];
        int r = fat_next(io, s, &f, &at[depth], e, buf);
        if (r < 0) complete = false;
        if (r <= 0) {
            if (!depth--) break;
            name.whole = false;
            continue;
        }
        if (++seen > FAT_ENTRIES_MAX) return false;
        if (e[0] == 0xE5) { name.whole = false; continue; }
        if ((e[11] & 0x3F) == 0x0F) { fat_long(&name, e); continue; }
        if (e[11] & 0x08 || e[0] == '.') { name.whole = false; continue; }     /* the label, "." and ".." */
        fat_short(&name, e);
        name.whole = false;
        bool dir = e[11] & 0x10;
        uint32_t base = at[depth].path, n = base, i = 0;
        while (name.text[i] && n + 2 < sizeof(path)) path[n++] = name.text[i++];
        if (name.text[i]) complete = false;
        path[n] = 0;
        bool in_efi_boot = depth == 2 && base == 9 && lower(path[0]) == 'e' && lower(path[1]) == 'f' &&
                           lower(path[2]) == 'i' && lower(path[4]) == 'b' && lower(path[5]) == 'o' &&
                           lower(path[6]) == 'o' && lower(path[7]) == 't';
        bool loader = !dir && efi_file(name.text), bcd = !dir && name_is(name.text, "bcd");
        esp->bootmgfw |= !dir && name_is(name.text, "bootmgfw.efi");
        esp->bcd |= bcd;
        esp->fallback |= loader && in_efi_boot;
        /* "Microsoft" without its long name is MICROS~1 */
        esp->microsoft |= dir && depth == 1 && (name_is(name.text, "microsoft") || name_is(name.text, "micros~1"));
        if (fn && (!depth || loader || bcd)) fn(ctx, path, dir);
        if (!dir) continue;
        uint32_t cluster = (uint32_t)le16(e + 20) << 16 | le16(e + 26);
        if (!cluster) continue;                                 /* a folder without content */
        if (depth + 1 == FAT_DEPTH_MAX || n + 2 >= sizeof(path) || cluster < 2) { complete = false; continue; }
        path[n++] = '/';
        at[++depth] = (struct fat_pos){ .cluster = cluster, .path = n };
    }
    return complete;
}

/* The cluster chain of a file into out. False: the chain ends early or is not understood. */
static bool fat_read(const struct gpt_io *io, struct disk_scan *s, const struct fat *f, uint32_t cluster,
                     uint8_t *out, uint32_t size, uint8_t *buf)
{
    uint32_t ss = io->sector_size, done = 0;
    while (done < size) {
        if (cluster < 2 || cluster - 2 >= f->clusters) return false;
        uint64_t lba = f->data + (uint64_t)(cluster - 2) * f->spc;
        for (uint32_t i = 0; i < f->spc && done < size; i++) {
            if (lba + i >= f->count || !sector(io, s, f->first + lba + i, buf)) return false;
            uint32_t n = size - done < ss ? size - done : ss;
            __builtin_memcpy(out + done, buf, n);
            done += n;
        }
        if (done == size) break;
        uint32_t off = cluster * (f->wide ? 4 : 2);
        if (!sector(io, s, f->first + f->fats + off / ss, buf)) return false;
        cluster = f->wide ? le32(buf + off % ss) & 0x0FFFFFFF : le16(buf + off % ss);
    }
    return true;
}

int disk_file_load(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t sectors, const char *path,
                   void *out, uint32_t max, uint32_t *size, void *work)
{
    uint8_t *buf = work;
    struct fat f;
    if (!fat_open(io, s, first, sectors, &f, buf)) return -5;
    struct fat_pos at = { .cluster = f.root_cluster };
    struct fat_name name = { .next = 0 };
    unsigned seen = 0;
    for (;;) {
        uint8_t e[32];
        int r = fat_next(io, s, &f, &at, e, buf);
        if (r < 0 || ++seen > FAT_ENTRIES_MAX) return -5;
        if (!r) return -2;
        if (e[0] == 0xE5) { name.whole = false; continue; }
        if ((e[11] & 0x3F) == 0x0F) { fat_long(&name, e); continue; }
        if (e[11] & 0x08 || e[0] == '.') { name.whole = false; continue; }
        fat_short(&name, e);
        name.whole = false;
        unsigned n = 0;
        while (name.text[n] && path[n] && path[n] != '/' && lower(name.text[n]) == lower(path[n])) n++;
        if (name.text[n] || (path[n] && path[n] != '/')) continue;
        uint32_t cluster = (uint32_t)le16(e + 20) << 16 | le16(e + 26);
        if (path[n] == '/') {
            if (!(e[11] & 0x10) || cluster < 2) return -2;
            path += n + 1;
            at = (struct fat_pos){ .cluster = cluster };
            continue;
        }
        if (e[11] & 0x10) return -2;
        *size = le32(e + 28);
        if (*size > max) return -28;
        return fat_read(io, s, &f, cluster, out, *size, buf) ? 0 : -5;
    }
}

/* ---- just enough NTFS to see whether a volume holds Windows: its label and the names in its root directory.
 * Everything that is not as expected makes the answer "cannot tell", which locks the disk. ---- */
#define NTFS_RECORD_MAX  4096u          /* bytes of a file record or an index block that are read */
#define NTFS_RUNS_MAX    32             /* pieces the root directory's index may lie in */
#define NTFS_BLOCKS_MAX  1024u          /* index blocks that are looked at */
#define NTFS_HOLDERS_MAX 8              /* records the root directory may be spread over */
#define NTFS_REC_MFT     0
#define NTFS_REC_VOLUME  3
#define NTFS_REC_BITMAP  6
#define NTFS_BITMAP_MAX  (64u << 20)     /* bytes of $Bitmap that are counted: 2 TB of 4 KB clusters */
#define NTFS_REC_ROOT    5

struct ntfs {
    uint64_t first, count;              /* the volume: sectors of the disk */
    uint64_t cluster, clusters, mft;    /* bytes of a cluster, clusters of the volume, where the MFT starts */
    uint32_t record, block;             /* bytes of a file record and of an index block */
    unsigned nmft;                      /* runs of the MFT, 0: only its first records can be read */
    struct run { uint64_t lcn, clusters; } mftrun[NTFS_RUNS_MAX];
};

/* Read a structure of 'len' bytes (a multiple of the sector size) at 'at' bytes into the volume, check its
 * signature and put back the two bytes at the end of every 512 that the update sequence took. */
static bool ntfs_get(const struct gpt_io *io, struct disk_scan *s, const struct ntfs *v, uint64_t at, uint32_t len,
                     const char *magic, uint8_t *buf)
{
    uint32_t ss = io->sector_size;
    if (at % ss) return false;
    for (uint32_t done = 0; done < len; done += ss) {
        uint64_t sec = (at + done) / ss;
        if (sec >= v->count || !sector(io, s, v->first + sec, buf + done)) return false;
    }
    if (!same(buf, magic, 4)) return false;
    uint32_t usa = le16(buf + 4), n = le16(buf + 6);
    if (n != len / 512 + 1 || usa < 8 || usa + 2 * n > 510) return false;
    for (uint32_t i = 1; i < n; i++) {
        uint8_t *end = buf + i * 512 - 2;
        if (!same(end, buf + usa, 2)) return false;         /* a torn write */
        __builtin_memcpy(end, buf + usa + 2 * i, 2);
    }
    return true;
}

/* The attribute of 'type' at or after offset *at of a file record; NULL at the end. *bad: the record lies. */
static const uint8_t *ntfs_attr(const struct ntfs *v, const uint8_t *rec, uint32_t *at, uint32_t type, bool *bad)
{
    while (*at + 16 <= v->record) {
        const uint8_t *a = rec + *at;
        uint32_t t = le32(a), len;
        if (t == 0xffffffffu) return 0;
        len = le32(a + 4);
        if (len < 24 || len % 8 || len > v->record - *at) break;
        *at += len;
        if (t == type) return a;
    }
    *bad = true;
    return 0;
}

/* The value of a resident attribute, at least 'min' bytes of it */
static const uint8_t *ntfs_value(const uint8_t *a, uint32_t min, uint32_t *len)
{
    uint32_t alen = le32(a + 4), vlen = le32(a + 16), off = le16(a + 20);
    if (a[8] || off > alen || vlen > alen - off || vlen < min) return 0;
    *len = vlen;
    return a + off;
}

/* Where a nonresident attribute, or the part of one that starts at cluster 'vcn' of it, lies. Appends to out
 * (n runs there already). The new number of runs, 0: not understood. */
static unsigned ntfs_runs(const struct ntfs *v, const uint8_t *a, uint64_t vcn, struct run *out, unsigned n)
{
    uint32_t len = le32(a + 4);
    if (!a[8] || len < 64 || le16(a + 12) || le64(a + 16) != vcn) return 0;  /* compressed, encrypted, out of order */
    uint32_t at = le16(a + 32);
    int64_t lcn = 0;
    unsigned before = n;
    while (at < len && a[at]) {
        unsigned cn = a[at] & 15, on = a[at] >> 4;
        if (!cn || cn > 8 || !on || on > 8 || n == NTFS_RUNS_MAX || at + 1 + cn + on > len) return 0;  /* on 0: sparse */
        uint64_t count = 0, delta = 0;
        for (unsigned i = 0; i < cn; i++) count |= (uint64_t)a[at + 1 + i] << 8 * i;
        for (unsigned i = 0; i < on; i++) delta |= (uint64_t)a[at + 1 + cn + i] << 8 * i;
        if (on < 8 && (a[at + cn + on] & 0x80)) delta |= ~0ull << 8 * on;       /* signed */
        lcn = (int64_t)((uint64_t)lcn + delta);
        if (lcn < 0 || !count || count > v->clusters || (uint64_t)lcn > v->clusters - count) return 0;
        out[n++] = (struct run){ (uint64_t)lcn, count };
        at += 1 + cn + on;
    }
    return at < len && n > before ? n : 0;
}

/* File record n. The first records lie at the MFT's start in one piece; the others are found through its runs. */
static bool ntfs_record(const struct gpt_io *io, struct disk_scan *s, const struct ntfs *v, uint64_t n, uint8_t *buf)
{
    uint64_t at = (uint64_t)n * v->record, pos = v->mft + at;
    if (n >= 16) {
        unsigned r = 0;
        for (; r < v->nmft && at >= v->mftrun[r].clusters * v->cluster; r++) at -= v->mftrun[r].clusters * v->cluster;
        if (r == v->nmft || at % v->cluster + v->record > v->cluster * v->mftrun[r].clusters) return false;
        pos = v->mftrun[r].lcn * v->cluster + at;
    }
    return ntfs_get(io, s, v, pos, v->record, "FILE", buf) && (le16(buf + 22) & 1);
}

static void ntfs_label(const struct gpt_io *io, struct disk_scan *s, const struct ntfs *v, char *out, uint8_t *buf)
{
    if (!ntfs_record(io, s, v, NTFS_REC_VOLUME, buf)) return;
    uint32_t at = le16(buf + 20), len;
    bool bad = false;
    const uint8_t *a = ntfs_attr(v, buf, &at, 0x60, &bad), *name = a ? ntfs_value(a, 0, &len) : 0;
    if (!name) return;
    unsigned n = 0;
    for (uint32_t i = 0; i + 1 < len && n + 1 < SCAN_LABEL; i += 2)
        out[n++] = !name[i + 1] && name[i] >= 32 && name[i] < 127 ? (char)name[i] : '?';
    out[n] = 0;
}

/* A name in the root directory that says Windows is, or was started from, here, or that Windows keeps programs,
 * accounts or its memory on this volume (a second disk of an installation) */
static bool windows_name(const uint8_t *utf16, unsigned n)
{
    static const char *const names[] = { "windows", "windows.old", "winnt", "$windows.~bt", "bootmgr", "ntldr",
                                         "boot", "efi", "users", "program files", "program files (x86)",
                                         "programdata", "windowsapps", "pagefile.sys", "swapfile.sys",
                                         "hiberfil.sys" };
    for (unsigned k = 0; k < sizeof(names) / sizeof(*names); k++) {
        unsigned i = 0;
        for (; i < n && names[k][i]; i++) {
            uint8_t c = utf16[2 * i];
            if (utf16[2 * i + 1] || (c >= 'A' && c <= 'Z' ? c + 32 : c) != (uint8_t)names[k][i]) break;
        }
        if (i == n && !names[k][i]) return true;
    }
    return false;
}

/* The entries of one index node: header is its index header, 'room' the bytes from there to the node's end.
 * False: the node is not as expected. */
/* What is found in a root directory, and who wants to hear its names (NULL: nobody) */
struct found {
    bool windows;
    scan_name_fn fn;
    void *ctx;
    uint32_t unit, block;                       /* bytes of a step of a child's number, and of an index block */
    uint8_t child[NTFS_BLOCKS_MAX / 8];         /* the index blocks that some entry points to */
};

static void ntfs_name(const struct found *found, const uint8_t *e)
{
    /* the DOS twin of a long name, and the file system's own files (the first 16 records) */
    if (!found->fn || e[16 + 65] == 2 || (le64(e) & 0xffffffffffffull) < 16) return;
    char name[96];
    unsigned n = 0;
    for (unsigned i = 0; i < e[16 + 64] && n + 1 < sizeof(name); i++) {
        uint8_t lo = e[16 + 66 + 2 * i], hi = e[16 + 67 + 2 * i];
        name[n++] = !hi && lo >= 32 && lo < 127 ? (char)lo : '?';
    }
    name[n] = 0;
    found->fn(found->ctx, name, le32(e + 16 + 56) & 0x10000000u);
}

static bool ntfs_entries(const uint8_t *header, uint32_t room, struct found *found)
{
    if (room < 16) return false;
    uint32_t at = le32(header), used = le32(header + 4);
    if (used > room || at < 16) return false;
    while (at + 16 <= used) {
        const uint8_t *e = header + at;
        uint32_t len = le16(e + 8), klen = le16(e + 10);
        if (len < 16 || len % 8 || len > used - at) return false;
        if (le16(e + 12) & 1) {                             /* it points to a block with more names */
            if (len < 24) return false;
            uint64_t vcn = le64(e + len - 8);
            if (vcn >= (uint64_t)NTFS_BLOCKS_MAX * NTFS_RECORD_MAX) return false;
            uint64_t child = vcn * found->unit / found->block;
            if (child >= NTFS_BLOCKS_MAX) return false;
            found->child[child / 8] |= (uint8_t)(1u << child % 8);
        }
        if (le16(e + 12) & 2) return true;                  /* the last entry has no name */
        if (klen < 66 || klen > len - 16 || 66u + 2 * e[16 + 64] > klen) return false;
        if (windows_name(e + 16 + 66, e[16 + 64])) found->windows = true;
        ntfs_name(found, e);
        at += len;
    }
    return false;                                           /* no last entry */
}

static const uint8_t i30[8] = { '$', 0, 'I', 0, '3', 0, '0', 0 };

/* The records that hold parts of the root directory's index, from the attribute list of its record in buf.
 * In the order of the list, which is by type and then by place in the attribute. 0: not understood. */
static unsigned ntfs_holders(const struct gpt_io *io, struct disk_scan *s, const struct ntfs *v, const uint8_t *a,
                             uint64_t *out, uint8_t *buf)
{
    uint32_t len;
    const uint8_t *list;
    if (!a[8]) {
        if (!(list = ntfs_value(a, 0, &len))) return 0;
    } else {
        struct run runs[NTFS_RUNS_MAX];
        uint32_t ss = io->sector_size;
        if (!ntfs_runs(v, a, 0, runs, 0)) return 0;
        uint64_t size = le64(a + 48);
        if (size > NTFS_RECORD_MAX || size > runs[0].clusters * v->cluster) return 0;
        len = (uint32_t)size;
        for (uint32_t done = 0; done < len; done += ss) {
            uint64_t sec = (runs[0].lcn * v->cluster + done) / ss;
            if (sec >= v->count || !sector(io, s, v->first + sec, buf + done)) return 0;
        }
        list = buf;
    }
    unsigned n = 0;
    for (uint32_t at = 0; at + 26 <= len; ) {
        const uint8_t *e = list + at;
        uint32_t type = le32(e), elen = le16(e + 4);
        if (elen < 26 || elen % 8 || elen > len - at) return 0;
        if ((type == 0x90 || type == 0xA0 || type == 0xB0) && e[6] == 4 && e[7] + 8u <= elen && same(e + e[7], i30, 8)) {
            uint64_t record = le64(e + 16) & 0xffffffffffffull;
            unsigned known = 0;
            while (known < n && out[known] != record) known++;
            if (known == n) {
                if (n == NTFS_HOLDERS_MAX) return 0;
                out[n++] = record;
            }
        }
        at += elen;
    }
    return n;
}

/* The bits that say which index blocks of a directory are in use, from its $BITMAP attribute: up to 'room'
 * bytes. How many there are, 0: not understood. */
static uint32_t ntfs_bitmap(const struct gpt_io *io, struct disk_scan *s, const struct ntfs *v, const uint8_t *a,
                            uint8_t *out, uint32_t room, uint8_t *buf)
{
    uint32_t len;
    if (!a[8]) {
        const uint8_t *val = ntfs_value(a, 1, &len);
        if (!val) return 0;
        if (len > room) len = room;
        __builtin_memcpy(out, val, len);
        return len;
    }
    struct run runs[NTFS_RUNS_MAX];
    if (le32(a + 4) < 64 || !ntfs_runs(v, a, 0, runs, 0)) return 0;
    uint64_t sec = runs[0].lcn * v->cluster / io->sector_size, size = le64(a + 48);
    if (!size || sec >= v->count || !sector(io, s, v->first + sec, buf)) return 0;
    len = size < room ? (uint32_t)size : room;
    __builtin_memcpy(out, buf, len);
    return len;
}

/* The root directory. False: it could not be read and understood completely. Every index block that the
 * directory's bitmap marks as used must be a good one. */
static bool ntfs_root(const struct gpt_io *io, struct disk_scan *s, const struct ntfs *v, struct found *found, uint8_t *buf)
{
    if (!ntfs_record(io, s, v, NTFS_REC_ROOT, buf) || !(le16(buf + 22) & 2)) return false;
    struct run runs[NTFS_RUNS_MAX];
    uint64_t holder[NTFS_HOLDERS_MAX] = { NTFS_REC_ROOT };
    unsigned nholders = 1, nruns = 0;
    uint64_t bytes = 0, clusters = 0;
    bool bad = false, root = false, large = false;
    uint32_t mapped = 0;                        /* bytes of the bitmap */
    uint8_t map[NTFS_BLOCKS_MAX / 8] = { 0 };
    uint32_t at = le16(buf + 20);
    const uint8_t *list = ntfs_attr(v, buf, &at, 0x20, &bad);
    if (bad) return false;
    if (list) {
        uint8_t attr[256];                      /* a copy: the list itself may be read into buf */
        if (le32(list + 4) > sizeof(attr)) return false;
        __builtin_memcpy(attr, list, le32(list + 4));
        if (!(nholders = ntfs_holders(io, s, v, attr, holder, buf))) return false;
    }
    found->unit = v->block >= v->cluster ? (uint32_t)v->cluster : 512;
    found->block = v->block;
    for (unsigned h = 0; h < nholders; h++) {
        if (!ntfs_record(io, s, v, holder[h], buf)) return false;
        if (holder[h] != NTFS_REC_ROOT && (le64(buf + 32) & 0xffffffffffffull) != NTFS_REC_ROOT) return false;
        uint32_t end = at = le16(buf + 20), len;
        for (;;) {
            const uint8_t *a = ntfs_attr(v, buf, &end, 0x90, &bad);
            if (!a) break;
            const uint8_t *val = ntfs_value(a, 32, &len);
            if (!val || a[9] != 4 || le16(a + 10) + 8u > le32(a + 4) || !same(a + le16(a + 10), i30, 8)) return false;
            if (!ntfs_entries(val + 16, len - 16, found)) return false;
            large = val[16 + 12] & 1;
            root = true;
        }
        for (end = at;;) {
            const uint8_t *a = ntfs_attr(v, buf, &end, 0xA0, &bad);
            if (!a) break;
            if (!clusters) bytes = le32(a + 4) >= 64 ? le64(a + 48) : 0;    /* said by the first part */
            if (!(nruns = ntfs_runs(v, a, clusters, runs, nruns))) return false;
            clusters = 0;
            for (unsigned r = 0; r < nruns; r++) clusters += runs[r].clusters;
        }
        for (end = at;;) {
            const uint8_t *a = ntfs_attr(v, buf, &end, 0xB0, &bad);
            if (!a) break;
            if (le32(a + 4) < 32 || a[9] != 4 || le16(a + 10) + 8u > le32(a + 4) || !same(a + le16(a + 10), i30, 8))
                continue;
            if (mapped) return false;
            uint8_t attr[256];                  /* a copy: the bitmap may be read into buf */
            uint32_t alen = le32(a + 4);
            if (alen > sizeof(attr)) return false;
            __builtin_memcpy(attr, a, alen);
            if (!(mapped = ntfs_bitmap(io, s, v, attr, map, sizeof(map), buf))) return false;
            if (attr[8]) break;                 /* buf no longer holds the record */
        }
        if (bad) return false;
    }
    if (!root || (large && !nruns)) return false;
    if (!nruns) return true;
    if (!bytes || bytes % v->block || bytes / v->block > NTFS_BLOCKS_MAX || bytes / v->block > 8ull * mapped) return false;

    uint32_t used = 0;
    for (uint32_t i = 0; i < sizeof(map); i++) used |= map[i];
    if (large && !used) return false;                       /* a bitmap that hides every block */

    uint64_t done = 0;                                      /* bytes of the index looked at */
    for (unsigned r = 0; r < nruns && done < bytes; r++) {
        uint64_t size = runs[r].clusters * v->cluster;
        if (size % v->block) return false;                  /* a block that crosses two runs */
        for (uint64_t off = 0; off < size && done < bytes; off += v->block, done += v->block) {
            uint64_t pos = runs[r].lcn * v->cluster + off, block = done / v->block;
            if (!(map[block / 8] >> block % 8 & 1)) continue;       /* free: what it says is stale */
            if (!ntfs_get(io, s, v, pos, v->block, "INDX", buf)) return false;
            if (!ntfs_entries(buf + 24, v->block - 24, found)) return false;
        }
    }
    for (uint32_t i = 0; i < sizeof(map); i++)
        if (found->child[i] & ~(i < mapped ? map[i] : 0)) return false;     /* a block in use marked as free */
    return done >= bytes;
}

/* Size of a record or block from the boot sector: clusters, or a power of two when negative */
static uint32_t ntfs_size(uint8_t raw, uint64_t cluster)
{
    int8_t v = (int8_t)raw;
    uint64_t n = v > 0 ? v * cluster : v > -31 ? 1u << -v : 0;
    return n <= NTFS_RECORD_MAX && n >= 512 && !(n & (n - 1)) ? (uint32_t)n : 0;
}

/* The volume of 'count' sectors at 'first'. False: its boot sector is not understood. */
static bool ntfs_open(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count, struct ntfs *v,
                      uint8_t *buf)
{
    uint32_t ss = io->sector_size;
    if (!sector(io, s, first, buf)) return false;
    uint32_t spc = buf[13] > 0x80 && 256 - buf[13] < 16 ? 1u << (256 - buf[13]) : buf[13];
    *v = (struct ntfs){ .first = first, .count = count, .cluster = (uint64_t)spc * ss };
    uint64_t total = le64(buf + 40), mft = le64(buf + 48);
    if (le16(buf + 11) != ss || !spc || (spc & (spc - 1)) || !total || total > count) return false;
    v->clusters = total / spc;
    v->record = ntfs_size(buf[64], v->cluster);
    v->block = ntfs_size(buf[68], v->cluster);
    if (!v->record || !v->block || v->record < ss || v->block < ss || mft >= v->clusters) return false;
    v->mft = mft * v->cluster;
    /* where the MFT's later records are: its own first record says */
    if (ntfs_record(io, s, v, NTFS_REC_MFT, buf)) {
        uint32_t at = le16(buf + 20);
        bool bad = false;
        const uint8_t *a = ntfs_attr(v, buf, &at, 0x80, &bad);
        if (a) v->nmft = ntfs_runs(v, a, 0, v->mftrun, 0);
    }
    return true;
}

/* The label and the root directory of an NTFS volume. False: not read and understood completely. */
static bool ntfs_look(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count,
                      struct found *found, char *label, uint8_t *buf)
{
    struct ntfs v;
    if (ntfs_open(io, s, first, count, &v, buf)) {
        if (label) ntfs_label(io, s, &v, label, buf);
        if (ntfs_root(io, s, &v, found, buf)) return true;
    }
    s->locks |= LOCK_UNKNOWN;
    return false;
}

/* Clusters in use, from the bits of $Bitmap (record 6). False: not understood, or larger than is read. */
static bool ntfs_used(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count, uint8_t *buf,
                      uint64_t *bytes)
{
    struct ntfs v;
    if (!ntfs_open(io, s, first, count, &v, buf) || !ntfs_record(io, s, &v, NTFS_REC_BITMAP, buf)) return false;
    uint32_t at = le16(buf + 20), ss = io->sector_size;
    bool bad = false;
    const uint8_t *a = ntfs_attr(&v, buf, &at, 0x80, &bad);
    struct run runs[NTFS_RUNS_MAX];
    unsigned n = a ? ntfs_runs(&v, a, 0, runs, 0) : 0;
    uint64_t left = (v.clusters + 7) / 8, used = 0, seen = 0;
    if (!n || left > NTFS_BITMAP_MAX) return false;
    for (unsigned r = 0; r < n && left; r++) {
        for (uint64_t off = 0; off < runs[r].clusters * v.cluster && left; off += ss) {
            uint64_t sec = (runs[r].lcn * v.cluster + off) / ss;
            if (sec >= v.count || !sector(io, s, v.first + sec, buf)) return false;
            for (uint32_t i = 0; i < ss && left; i++, left--)
                for (unsigned bit = 0; bit < 8 && seen < v.clusters; bit++, seen++) used += buf[i] >> bit & 1;
        }
    }
    *bytes = used * v.cluster;
    return !left;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* FAT16 keeps no count: the clusters its table marks as used */
static bool fat16_used(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t count, uint8_t *buf,
                       uint64_t *bytes)
{
    uint32_t ss = io->sector_size, spc = buf[13], reserved = le16(buf + 14), nfats = buf[16];
    uint32_t root = (le16(buf + 17) * 32u + ss - 1) / ss, fat = le16(buf + 22);
    uint64_t total = le16(buf + 19) ? le16(buf + 19) : le32(buf + 32);
    uint64_t data = reserved + (uint64_t)nfats * fat + root;
    if (le16(buf + 11) != ss || !spc || (spc & (spc - 1)) || !reserved || !nfats || nfats > 2 || total > count ||
        total <= data)
        return false;
    uint64_t clusters = (total - data) / spc, used = 0;
    /* fewer is FAT12, whose entries are packed differently */
    if (clusters < 4085 || clusters >= 65525 || (clusters + 2) * 2 > (uint64_t)fat * ss) return false;
    for (uint64_t c = 2; c < clusters + 2; c++) {
        uint32_t at = (uint32_t)(c * 2 % ss);
        if ((c == 2 || !at) && !sector(io, s, first + reserved + c * 2 / ss, buf)) return false;
        used += le16(buf + at) != 0;
    }
    *bytes = used * spc * ss;
    return true;
}

bool disk_used(const struct gpt_io *io, struct disk_scan *s, enum scan_fs fs, uint64_t first, uint64_t count,
               void *work, uint64_t *bytes)
{
    uint8_t *buf = work;
    uint32_t ss = io->sector_size;
    if (first >= io->sectors || count > io->sectors - first) return false;
    uint64_t at = fs == FS_EXT ? 1024 / ss : fs == FS_BTRFS ? 65536 / ss : 0;
    if (fs == FS_NTFS) return ntfs_used(io, s, first, count, buf, bytes);
    if ((fs != FS_EXT && fs != FS_BTRFS && fs != FS_XFS && fs != FS_EXFAT && fs != FS_FAT) || at >= count ||
        !sector(io, s, first + at, buf))
        return false;
    const uint8_t *sb = buf + (fs == FS_EXT ? 1024 % ss : 0);
    uint64_t total, unused, unit;
    switch (fs) {
    case FS_EXT: {
        bool wide = le32(sb + 96) & 0x80;
        total = le32(sb + 4) | (wide ? (uint64_t)le32(sb + 0x150) << 32 : 0);
        unused = le32(sb + 12) | (wide ? (uint64_t)le32(sb + 0x158) << 32 : 0);
        if (le32(sb + 24) > 6) return false;
        unit = 1024u << le32(sb + 24);
        break;
    }
    case FS_BTRFS:
        total = le64(sb + 0x70);
        unused = total - le64(sb + 0x78);
        unit = 1;
        break;
    case FS_XFS:
        unit = be32(sb + 4);
        total = be64(sb + 8);
        unused = be64(sb + 144);
        break;
    case FS_EXFAT:
        if (sb[112] > 100 || sb[108] < 9 || sb[108] > 12) return false;
        total = le64(sb + 72);
        unused = total - total / 100 * sb[112];
        unit = 1u << sb[108];
        break;
    default: {
        if (le16(sb + 22)) return fat16_used(io, s, first, count, buf, bytes);
        /* FAT32: the count kept beside the boot sector */
        uint32_t spc = sb[13], reserved = le16(sb + 14), nfats = sb[16], fat = le32(sb + 36), info = le16(sb + 48);
        uint64_t sectors = le32(sb + 32);
        if (!spc || !fat || sectors < reserved + (uint64_t)nfats * fat || info >= count) return false;
        total = (sectors - reserved - (uint64_t)nfats * fat) / spc;
        unit = (uint64_t)spc * ss;
        if (!sector(io, s, first + info, buf) || le32(buf + 484) != 0x61417272u) return false;
        unused = le32(buf + 488);
        break;
    }
    }
    if (unused > total || !unit || total > ~0ull / unit) return false;
    *bytes = (total - unused) * unit;
    return true;
}

/* The label in a FAT boot sector */
static void fat_label(const struct gpt_io *io, struct disk_scan *s, uint64_t first, char *out, uint8_t *buf)
{
    if (!sector(io, s, first, buf)) return;
    const uint8_t *name = buf + (le16(buf + 22) ? 43 : 71);
    unsigned n = 0;
    for (unsigned i = 0; i < 11 && name[i]; i++) out[n++] = name[i] >= 32 && name[i] < 127 ? (char)name[i] : '?';
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    if (same((const uint8_t *)out, "NO NAME", 8)) out[0] = 0;
}

static void look_inside(const struct gpt_io *io, struct disk_scan *s, enum scan_fs fs, uint64_t first, uint64_t count,
                        bool *windows, char *label, uint8_t *buf)
{
    if (fs == FS_NTFS) {
        struct found found = { 0 };
        ntfs_look(io, s, first, count, &found, label, buf);
        *windows = found.windows;
    } else if (fs == FS_FAT) fat_label(io, s, first, label, buf);
    if (*windows) s->locks |= LOCK_WINDOWS;
}

/* ---- the disk ---- */
static void add(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t sectors, enum scan_kind kind,
                uint8_t *buf)
{
    if (s->nparts == SCAN_PARTS) { s->locks |= LOCK_UNKNOWN; return; }
    struct scan_part *p = &s->part[s->nparts++];
    p->first = first;
    p->sectors = sectors;
    p->kind = kind;
    p->fs = FS_UNKNOWN;
    p->active = false;
    p->windows_boot = false;
    p->windows_install = false;
    p->label[0] = 0;
    if (kind == KIND_EXTENDED) { s->locks |= LOCK_UNKNOWN; return; }     /* its partitions are not followed */
    if (first >= io->sectors || sectors > io->sectors - first) { s->locks |= LOCK_UNKNOWN; return; }
    p->fs = probe_fs(io, s, first, sectors, buf);
    look_inside(io, s, p->fs, first, sectors, &p->windows_install, p->label, buf);
    /* a data partition whose content nobody here knows may be anything */
    if (kind == KIND_MS_DATA && p->fs == FS_UNKNOWN) s->locks |= LOCK_UNKNOWN;
    if (kind == KIND_ESP) {
        struct scan_esp esp = { 0 };
        if (p->fs != FS_FAT || !fat_walk(io, s, first, sectors, &esp, 0, 0, buf)) s->locks |= LOCK_UNKNOWN;
        p->windows_boot = esp.microsoft || esp.bootmgfw || esp.bcd;
    }
}

static unsigned fs_locks(enum scan_fs f)
{
    switch (f) {
    case FS_BITLOCKER: case FS_REFS: return LOCK_WINDOWS;    /* NTFS: by what is in it */
    case FS_EXT: case FS_LUKS: case FS_XFS: case FS_BTRFS: return LOCK_LINUX;
    default: return 0;
    }
}

static unsigned kind_locks(enum scan_kind k)
{
    switch (k) {
    case KIND_ESP: return LOCK_EFI;
    case KIND_MS_RECOVERY: case KIND_MS_DYNAMIC: return LOCK_WINDOWS;    /* a reserved partition alone: no */
    case KIND_LINUX: case KIND_LINUX_SWAP: return LOCK_LINUX;
    case KIND_OTHER_OS: return LOCK_OTHER_OS;
    default: return 0;                      /* basic data is what its file system says */
    }
}

void disk_scan(const struct gpt_io *io, struct disk_scan *s, struct gpt_table *t, void *work)
{
    uint8_t *buf = work;
    __builtin_memset(s, 0, sizeof(*s));
    int r = gpt_read(io, t, buf);
    if (r < 0) {
        s->table = SCAN_UNREADABLE;
        s->locks |= LOCK_UNREADABLE;
        return;
    }
    switch (r) {
    case GPT_OK:
        s->table = SCAN_GPT;
        for (unsigned i = 0; i < t->nparts; i++)
            add(io, s, t->part[i].first, t->part[i].last - t->part[i].first + 1, gpt_kind(t->part[i].type), buf);
        if (t->flags & GPT_F_HYBRID) s->locks |= LOCK_UNKNOWN;
        break;
    case GPT_NONE:
        s->table = SCAN_NO_TABLE;
        s->whole = probe_fs(io, s, 0, io->sectors, buf);
        look_inside(io, s, s->whole, 0, io->sectors, &s->whole_windows, s->whole_label, buf);
        break;
    case GPT_MBR: {
        /* A boot signature without a protective entry: an MBR table, or the boot sector of a file system
         * that covers the whole disk. */
        enum scan_fs fs = probe_fs(io, s, 0, io->sectors, buf);
        if (fs == FS_FAT || fs == FS_NTFS || fs == FS_BITLOCKER || fs == FS_EXFAT) {
            s->table = SCAN_NO_TABLE;
            s->whole = fs;
            look_inside(io, s, fs, 0, io->sectors, &s->whole_windows, s->whole_label, buf);
            break;
        }
        s->table = SCAN_MBR;
        uint8_t mbr[64];
        if (!sector(io, s, 0, buf)) return;
        __builtin_memcpy(mbr, buf + 446, sizeof(mbr));
        for (int i = 0; i < 4; i++) {
            const uint8_t *e = mbr + 16 * i;
            if (!e[4] || !le32(e + 12)) continue;
            unsigned n = s->nparts;
            add(io, s, le32(e + 8), le32(e + 12), mbr_kind(e[4]), buf);
            if (s->nparts > n && e[0] == 0x80) {
                s->part[n].active = true;
                s->locks |= LOCK_BOOTABLE;
            }
        }
        break;
    }
    default:
        s->table = SCAN_BAD_TABLE;
        s->locks |= LOCK_UNKNOWN;
        return;
    }
    if (raid_member(io, s, buf)) {
        s->locks |= LOCK_OTHER_OS;
        if (s->table == SCAN_NO_TABLE) s->whole = FS_RAID;
    }
    s->locks |= fs_locks(s->whole);
    for (unsigned i = 0; i < s->nparts; i++) s->locks |= kind_locks(s->part[i].kind) | fs_locks(s->part[i].fs);
}

bool disk_list_part(const struct gpt_io *io, struct disk_scan *s, const struct scan_part *p, void *buf,
                    scan_name_fn fn, void *ctx, struct scan_esp *esp)
{
    __builtin_memset(esp, 0, sizeof(*esp));
    bool inside = p->first < io->sectors && p->sectors <= io->sectors - p->first;
    if (p->kind == KIND_ESP)
        return inside && p->fs == FS_FAT && fat_walk(io, s, p->first, p->sectors, esp, fn, ctx, buf);
    if (p->fs != FS_NTFS) return true;
    struct found found = { .fn = fn, .ctx = ctx };
    return inside && ntfs_look(io, s, p->first, p->sectors, &found, 0, buf);
}

const char *scan_kind_name(enum scan_kind k)
{
    static const char *const names[] = { "other", "EFI system", "Microsoft reserved", "basic data", "Windows recovery",
        "Windows dynamic or storage space", "Linux", "Linux swap", "MeoOS", "extended", "another system", "MeoOS system" };
    return names[k];
}

const char *scan_fs_name(enum scan_fs f)
{
    static const char *const names[] = { "", "starts blank", "FAT", "NTFS", "BitLocker", "exFAT", "ext", "LUKS", "XFS", "btrfs", "RAID member", "ReFS" };
    return names[f];
}
