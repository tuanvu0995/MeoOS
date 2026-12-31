/* The warnings before a disk is erased (include/diskreport.h). */
#include "diskreport.h"

/* ---- text into one field; what does not fit is cut ---- */
struct text { char *at; size_t n, max; };

static void put(struct text *t, const char *s)
{
    while (*s && t->n + 1 < t->max) t->at[t->n++] = *s++;
    t->at[t->n] = 0;
}

const char *report_size(uint64_t bytes, char out[16])
{
    unsigned shift = bytes >> 40 ? 40 : bytes >> 30 ? 30 : bytes >> 20 ? 20 : 10;
    uint64_t whole = bytes >> shift, tenth = (bytes & ((1ull << shift) - 1)) * 10 >> shift;
    char digits[8], unit[2] = { shift == 40 ? 'T' : shift == 30 ? 'G' : shift == 20 ? 'M' : 'K', 0 };
    struct text t = { out, 0, 16 };
    unsigned n = sizeof(digits) - 1;
    digits[n] = 0;
    uint64_t v = whole;
    do digits[--n] = (char)('0' + v % 10); while ((v /= 10) && n);
    put(&t, digits + n);
    if (whole < 10 && tenth) {
        char part[3] = { '.', (char)('0' + tenth), 0 };
        put(&t, part);
    }
    put(&t, unit);
    return out;
}

/* ---- what one disk holds ---- */
struct found {
    bool windows, linux, meoos, other, encrypted_bitlocker, encrypted_luks, active;
    bool win_loader, other_loader;          /* loaders on its EFI partitions */
    bool win_volume, linux_volume;          /* a system's own volume, not only its boot files */
    char loaders[3][16];                    /* folders under EFI that hold a loader */
    unsigned nloaders;
};

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static bool starts(const char *s, const char *with)
{
    while (*with) if (lower(*s++) != *with++) return false;
    return true;
}

/* A name from an EFI partition: "EFI/<folder>/<file>.efi" names a loader */
static void loader(void *ctx, const char *path, bool dir)
{
    struct found *f = ctx;
    if (dir || !starts(path, "efi/")) return;
    path += 4;
    unsigned n = 0, len = 0;
    while (path[n] && path[n] != '/') n++;
    while (path[len]) len++;
    if (!path[n] || len < 4 || !starts(path + len - 4, ".efi")) return;
    if (starts(path, "boot/")) return;                              /* the fallback loader says nothing */
    bool windows = starts(path, "microsoft/") || starts(path, "micros~1/");     /* without its long name */
    f->win_loader |= windows;
    f->other_loader |= !windows;
    char name[16];
    struct text t = { name, 0, sizeof(name) };
    name[0] = 0;
    for (unsigned i = 0; i < n && i + 1 < sizeof(name); i++) { char c[2] = { path[i], 0 }; put(&t, c); }
    if (windows) { t.n = 0; put(&t, "Windows"); }
    for (unsigned i = 0; i < f->nloaders; i++)
        if (!__builtin_strcmp(f->loaders[i], name)) return;
    if (f->nloaders < 3) __builtin_memcpy(f->loaders[f->nloaders++], name, sizeof(name));
}

/* The disk scanned in w; with loaders: the names on its EFI partitions too */
static void look(const struct gpt_io *io, struct report_work *w, struct found *f, bool loaders)
{
    __builtin_memset(f, 0, sizeof(*f));
    struct disk_scan *s = &w->scan;
    disk_scan(io, s, &w->table, w->buf);
    f->win_volume = s->whole_windows;
    /* a system is what says so by itself: an encrypted volume alone names none */
    f->windows = s->whole_windows || s->whole == FS_REFS;
    f->linux = s->whole == FS_EXT || s->whole == FS_XFS || s->whole == FS_BTRFS;
    f->other = s->locks & LOCK_OTHER_OS && s->whole != FS_RAID;
    f->encrypted_bitlocker = s->whole == FS_BITLOCKER;
    f->encrypted_luks = s->whole == FS_LUKS;
    for (unsigned i = 0; i < s->nparts; i++) {
        const struct scan_part *p = &s->part[i];
        f->windows |= p->windows_boot || p->windows_install || p->kind == KIND_MS_RECOVERY ||
                      p->kind == KIND_MS_DYNAMIC || p->fs == FS_REFS;
        f->win_volume |= p->windows_install || p->fs == FS_BITLOCKER;
        f->linux |= p->kind == KIND_LINUX || p->kind == KIND_LINUX_SWAP || p->fs == FS_EXT || p->fs == FS_XFS ||
                    p->fs == FS_BTRFS;
        f->linux_volume |= p->kind == KIND_LINUX || p->fs == FS_EXT || p->fs == FS_BTRFS || p->fs == FS_XFS ||
                           p->fs == FS_LUKS;
        f->other |= p->kind == KIND_OTHER_OS;
        f->meoos |= p->kind == KIND_MEOOS || p->kind == KIND_MEOOS_SYSTEM;
        f->encrypted_bitlocker |= p->fs == FS_BITLOCKER;
        f->encrypted_luks |= p->fs == FS_LUKS;
        f->active |= p->active;
        if (loaders && p->kind == KIND_ESP) {
            struct scan_esp esp;
            disk_list_part(io, s, p, w->buf, loader, f, &esp);
            f->win_loader |= esp.bootmgfw || esp.microsoft;
        }
    }
    f->windows |= f->win_loader;
}

/* ---- a member of a Linux md set (superblock version 1) ---- */
struct md {
    uint8_t uuid[16];
    uint32_t disks;
    uint64_t sectors;                       /* of the whole set; 0: its level does not say */
};

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* The superblock of the region of 'count' sectors at 'first': at its start, 4 KiB in, or near its end */
static bool md_find(const struct gpt_io *io, uint64_t first, uint64_t count, uint8_t *buf, struct md *md)
{
    if (io->sector_size != 512 || count < 32 || first >= io->sectors || count > io->sectors - first) return false;
    const uint64_t at[] = { 8, 0, (count - 16) & ~(uint64_t)7 };
    for (unsigned i = 0; i < 3; i++) {
        if (io->read(io->ctx, first + at[i], buf, 1) || le32(buf) != 0xa92b4efcu || le32(buf + 4) != 1) continue;
        int32_t level = (int32_t)le32(buf + 72);
        uint32_t n = le32(buf + 92);
        uint64_t each = level ? le64(buf + 80) : le64(buf + 136);
        if (!n || n > 384 || each > ~0ull / 512 / 384) return false;
        uint64_t data = level == 0 ? n : level == 1 ? 1 : (level == 4 || level == 5) && n > 1 ? n - 1 :
                        level == 6 && n > 2 ? n - 2 : level == 10 ? n / 2 : 0;
        __builtin_memcpy(md->uuid, buf + 16, sizeof(md->uuid));
        md->disks = n;
        md->sectors = each * data;
        return true;
    }
    return false;
}

/* The disk as a whole, else the first of its partitions that is a member. table: work memory. */
static bool md_member(const struct gpt_io *io, struct gpt_table *table, uint8_t *buf, struct md *md)
{
    if (md_find(io, 0, io->sectors, buf, md)) return true;
    if (gpt_read(io, table, buf) != GPT_OK) return false;
    for (unsigned i = 0; i < table->nparts; i++)
        if (md_find(io, table->part[i].first, table->part[i].last - table->part[i].first + 1, buf, md)) return true;
    return false;
}

/* ---- the rows ---- */
static struct report_row *row(struct disk_report *r, uint8_t icon, const char *label)
{
    if (r->nrows == REPORT_ROWS) return 0;
    struct report_row *out = &r->row[r->nrows++];
    out->icon = icon;
    struct text t = { out->label, 0, sizeof(out->label) };
    put(&t, label);
    return out;
}

/* "412G used", or the size when nothing says what is used */
static void sized(struct report_row *out, uint64_t size, bool known, uint64_t used)
{
    if (!out) return;
    char text[16];
    struct text t = { out->size, 0, sizeof(out->size) };
    put(&t, report_size(known ? used : size, text));
    if (known) put(&t, " used");
}

enum holds { HOLDS_NOTHING, HOLDS_WINDOWS, HOLDS_LINUX, HOLDS_MEOOS, HOLDS_OTHER, HOLDS_VOLUME };

/* What a partition is to the person: a part of a system, a volume of files, or nothing to name */
static enum holds holds(const struct scan_part *p, const struct found *f)
{
    if (p->kind == KIND_ESP || p->kind == KIND_MS_RESERVED || p->kind == KIND_MS_RECOVERY ||
        p->kind == KIND_LINUX_SWAP || p->kind == KIND_EXTENDED)
        return HOLDS_NOTHING;
    if (p->windows_install || (p->fs == FS_BITLOCKER && f->windows)) return HOLDS_WINDOWS;
    if (p->kind == KIND_LINUX || p->fs == FS_EXT || (f->linux && (p->fs == FS_BTRFS || p->fs == FS_XFS)))
        return HOLDS_LINUX;
    if (p->kind == KIND_MEOOS || p->kind == KIND_MEOOS_SYSTEM) return HOLDS_MEOOS;
    if (p->kind == KIND_OTHER_OS) return HOLDS_OTHER;
    return HOLDS_VOLUME;
}

/* One row per system, with what its partitions use together, or take up when one cannot say */
static void systems(struct disk_report *out, const struct gpt_io *io, struct report_work *w, const struct found *f)
{
    static const char names[][16] = { "", "Windows", "Linux", "MeoOS", "Another system" };
    struct disk_scan *s = &w->scan;
    for (enum holds which = HOLDS_WINDOWS; which <= HOLDS_OTHER; which++) {
        uint64_t size = 0, used = 0, one;
        bool there = false, known = true;
        for (unsigned i = 0; i < s->nparts; i++) {
            const struct scan_part *p = &s->part[i];
            if (holds(p, f) != which) continue;
            there = true;
            size += p->sectors * io->sector_size;
            if (disk_used(io, s, p->fs, p->first, p->sectors, w->buf, &one)) used += one;
            else known = false;
        }
        bool whole = s->table == SCAN_NO_TABLE && which == HOLDS_WINDOWS && s->whole_windows;
        if (whole) { there = true; size = io->sectors * io->sector_size; known = false; }
        if (there) sized(row(out, REPORT_ICON_SYSTEM, names[which]), size, known, used);
    }
}

/* One volume: partition i, or (i < 0) the file system over the whole disk */
static void volume(struct disk_report *out, const struct gpt_io *io, struct report_work *w, int i)
{
    struct disk_scan *s = &w->scan;
    const struct scan_part *p = i < 0 ? 0 : &s->part[i];
    enum scan_fs fs = p ? p->fs : s->whole;
    uint64_t first = p ? p->first : 0, count = p ? p->sectors : io->sectors, used = 0;
    char name[40] = "";
    if (p && s->table == SCAN_GPT) gpt_name(&w->table.part[i], name, sizeof(name));
    const char *label = p ? (p->label[0] ? p->label : name) : s->whole_label;
    bool locked = fs == FS_BITLOCKER || fs == FS_LUKS, unknown = fs == FS_UNKNOWN || fs == FS_EMPTY_START;
    if (!label[0]) label = unknown ? "Unknown data" : scan_fs_name(fs);
    bool known = disk_used(io, s, fs, first, count, w->buf, &used);
    if (locked) label = "Encrypted volume";
    sized(row(out, locked ? REPORT_ICON_LOCK : unknown ? REPORT_ICON_UNKNOWN : REPORT_ICON_VOLUME, label),
          count * io->sector_size, known, used);
}

/* Rows [from, nrows) in the order of their labels */
static void sort_rows(struct disk_report *out, unsigned from)
{
    for (unsigned i = from + 1; i < out->nrows; i++)
        for (unsigned k = i; k > from && __builtin_strcmp(out->row[k - 1].label, out->row[k].label) > 0; k--) {
            struct report_row swap = out->row[k];
            out->row[k] = out->row[k - 1];
            out->row[k - 1] = swap;
        }
}

/* The files a firmware starts: the EFI partition's, with the systems its loaders name */
static void boot_files(struct disk_report *out, const struct gpt_io *io, struct report_work *w, const struct found *f)
{
    struct disk_scan *s = &w->scan;
    if (!f->nloaders) return;
    for (unsigned i = 0; i < s->nparts; i++) {
        const struct scan_part *p = &s->part[i];
        if (p->kind != KIND_ESP) continue;
        char words[35];
        struct text t = { words, 0, sizeof(words) };
        put(&t, "Boot files: ");
        for (unsigned k = 0; k < f->nloaders; k++) {
            put(&t, k ? ", " : "");
            put(&t, f->loaders[k]);
        }
        sized(row(out, REPORT_ICON_VOLUME, words), p->sectors * io->sector_size, false, 0);
        return;
    }
}

/* The set the disk belongs to: how many disks and how large, where its superblock says so, and the other disks
 * of it that are in the machine. set: the words of guard_set_member(). */
static void set_rows(struct disk_report *out, const struct report_disk *disks, unsigned n, unsigned target,
                     const char *set, struct report_work *w)
{
    const struct gpt_io *io = &disks[target].io;
    struct md md, other;
    char words[35], count[8] = { 0 };
    struct text t = { words, 0, sizeof(words) };
    if (!md_member(io, &w->table, w->buf, &md)) {
        put(&t, "Part of ");
        put(&t, set);
        sized(row(out, REPORT_ICON_SYSTEM, words), io->sectors * io->sector_size, false, 0);
        return;
    }
    unsigned k = sizeof(count) - 1, v = md.disks;
    do count[--k] = (char)('0' + v % 10); while ((v /= 10) && k);
    put(&t, "RAID set of ");
    put(&t, count + k);
    put(&t, md.disks == 1 ? " disk" : " disks");
    sized(row(out, REPORT_ICON_SYSTEM, words), md.sectors ? md.sectors * 512 : io->sectors * io->sector_size, false, 0);
    for (unsigned i = 0; i < n; i++) {
        if (i == target || !md_member(&disks[i].io, &w->table, w->buf, &other) ||
            __builtin_memcmp(other.uuid, md.uuid, sizeof(md.uuid)))
            continue;
        t.n = 0;
        put(&t, "With ");
        put(&t, disks[i].name);
        sized(row(out, REPORT_ICON_VOLUME, words), disks[i].io.sectors * disks[i].io.sector_size, false, 0);
    }
}

static void listed(struct text *t, bool there, const char *name, unsigned *n)
{
    if (!there) return;
    put(t, (*n)++ ? " and " : "");
    put(t, name);
}

void disk_report(const struct report_disk *disks, unsigned n, unsigned target, bool locked, struct report_work *w,
                 struct disk_report *out)
{
    __builtin_memset(out, 0, sizeof(*out));
    if (target >= n) return;
    const struct gpt_io *io = &disks[target].io;
    struct found f;
    look(io, w, &f, true);
    struct disk_scan *s = &w->scan;
    bool unreadable = locked || s->locks & LOCK_UNREADABLE, encrypted = f.encrypted_bitlocker || f.encrypted_luks;
    bool win_loader = f.win_loader, other_loader = f.other_loader;
    const char *set = guard_set_member(io, s, w->buf);
    for (unsigned i = 0; i < s->nparts; i++)
        if (s->part[i].kind == KIND_ESP || s->part[i].active) out->flags |= REPORT_BOOT;
    if (unreadable || encrypted) out->flags |= REPORT_UNREADABLE;
    if (set) out->flags |= REPORT_SET;
    if (f.windows || f.linux || f.meoos || f.other) out->flags |= REPORT_SYSTEM;

    /* the rows, while the disk's scan is still in w */
    uint64_t size = io->sectors * io->sector_size;
    if (unreadable) sized(row(out, REPORT_ICON_UNKNOWN, "Cannot be read"), size, false, 0);
    if (s->table == SCAN_BAD_TABLE) sized(row(out, REPORT_ICON_UNKNOWN, "Unknown partition table"), size, false, 0);
    unsigned before = out->nrows;
    systems(out, io, w, &f);
    unsigned from = out->nrows;
    bool own = from > before;                   /* a system lies here, not only the files that start one */
    if (s->table == SCAN_NO_TABLE) {
        if (s->whole != FS_EMPTY_START && !s->whole_windows && !unreadable && !set) volume(out, io, w, -1);
    } else
        for (unsigned i = 0; i < s->nparts; i++)
            if (holds(&s->part[i], &f) == HOLDS_VOLUME && !(set && s->part[i].fs == FS_RAID)) volume(out, io, w, (int)i);
    bool files = out->nrows > from || s->table == SCAN_BAD_TABLE;     /* volumes that are nobody's system */
    sort_rows(out, from);
    boot_files(out, io, w, &f);
    /* a box is never blank */
    if (!out->nrows && !set) {
        bool empty = s->table == SCAN_NO_TABLE ? s->whole == FS_EMPTY_START : s->table == SCAN_GPT && !s->nparts;
        sized(row(out, REPORT_ICON_VOLUME, empty ? "Empty" : "No files found"), size, false, 0);
    }
    if (set) {                                  /* first of all; this reads tables, so after the rows above */
        unsigned had = out->nrows;
        set_rows(out, disks, n, target, set, w);
        for (unsigned moved = 0; moved < out->nrows - had; moved++) {
            struct report_row one = out->row[had + moved];
            __builtin_memmove(&out->row[moved + 1], &out->row[moved], (had) * sizeof(one));
            out->row[moved] = one;
        }
    }

    /* a system on another disk that this disk's boot partition may start */
    const char *starts = 0, *on = 0;
    for (unsigned i = 0; (win_loader || other_loader) && !starts && i < n; i++) {
        if (i == target) continue;
        struct found o;
        look(&disks[i].io, w, &o, false);
        starts = win_loader && o.win_volume ? "Windows" : other_loader && o.linux_volume ? "Linux" : 0;
        on = disks[i].name;
    }
    if (starts) out->flags |= REPORT_OTHER_BOOT;

    struct text t = { out->warn[0], 0, REPORT_WIDTH };
    if (set) put(&t, "The whole set will be lost.");
    else if ((f.windows || f.linux || f.meoos || f.other) && (own || !starts)) {
        unsigned k = 0;
        listed(&t, f.windows, "Windows", &k);
        listed(&t, f.linux, "Linux", &k);
        listed(&t, f.meoos, "MeoOS", &k);
        listed(&t, f.other, "Another system", &k);
        put(&t, " will be deleted.");
    } else if (encrypted) put(&t, "Everything in it will be lost.");
    else if (unreadable || files) put(&t, "Everything on it will be lost.");

    if (!starts) return;
    if (t.n) t = (struct text){ out->warn[1], 0, REPORT_WIDTH };
    put(&t, starts);
    put(&t, " on ");
    unsigned len = 0, tail = 0, room = REPORT_LINE_CHARS - (unsigned)t.n - (sizeof(" may stop starting.") - 1);
    while (on[len]) len++;
    if (len <= room) put(&t, on);
    else {                                          /* cut the model, keep the end of the serial */
        while (tail < 16 && tail < len && on[len - 1 - tail] != ' ') tail++;
        for (unsigned i = 0; i + tail + 1 < room; i++) {
            char c[2] = { on[i], 0 };
            put(&t, c);
        }
        put(&t, on + len - tail - 1);
    }
    put(&t, " may stop starting.");
}
