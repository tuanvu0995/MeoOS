/* What is on the listed disks (include/disks.h): in the kernel log at boot and by the "lsdisk" command. Reads
 * every disk through its read-only view. */
#include "kernel.h"
#include "c3os.h"
#include "diskdrv.h"
#include "diskscan.h"

/* Decimal units, as on the box of the disk: 512G, 2.0T */
static void size_text(char *out, size_t n, uint64_t sectors, uint32_t sector_size)
{
    uint64_t mb = sectors * sector_size / 1000000;
    if (mb < 1000) ksnprintf(out, n, "%uM", (unsigned)mb);
    else if (mb < 1000000) ksnprintf(out, n, "%uG", (unsigned)((mb + 500) / 1000));
    else ksnprintf(out, n, "%u.%uT", (unsigned)(mb / 1000000), (unsigned)(mb / 100000 % 10));
}

static int view_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    const struct blockdev *dev = ctx;
    return dev->read(dev, lba, buf, count);
}

typedef void (*say_fn)(const char *line);

#define NAMES_MAX 200                   /* names of one partition that are printed */

struct names { say_fn say; unsigned n; };

static void name_line(void *ctx, const char *path, bool dir)
{
    struct names *names = ctx;
    if (names->n++ >= NAMES_MAX) return;
    char line[128];
    ksnprintf(line, sizeof(line), "    %s%s", path, dir ? "/" : "");
    names->say(line);
}

/* What is in an EFI system partition or an NTFS root, under its line in the listing */
static void list_names(const struct gpt_io *io, struct disk_scan *s, const struct scan_part *p, void *buf, say_fn say)
{
    if (p->kind != KIND_ESP && p->fs != FS_NTFS) return;
    struct names names = { .say = say };
    struct scan_esp esp;
    bool complete = disk_list_part(io, s, p, buf, name_line, &names, &esp);
    char line[160];
    if (names.n > NAMES_MAX) {
        ksnprintf(line, sizeof(line), "    ... and %u more names", names.n - NAMES_MAX);
        say(line);
    }
    if (p->kind == KIND_ESP) {
        ksnprintf(line, sizeof(line), "    boot files: Windows Boot Manager %s, BCD %s, loader in EFI/BOOT %s",
                  esp.bootmgfw ? "yes" : "no", esp.bcd ? "yes" : "no", esp.fallback ? "yes" : "no");
        say(line);
    }
    say(complete ? "    read completely" : "    NOT read completely: names may be missing, the disk stays locked");
}

static void report(unsigned n, const struct disk_info *d, struct disk_scan *s, struct gpt_table *t, void *buf,
                   say_fn say)
{
    static const char *const bus[] = { "virtio", "USB", "NVMe", "SATA" };
    char line[200], size[16];
    size_t serial = strlen(d->serial);
    size_text(size, sizeof(size), d->sectors, d->sector_size);
    ksnprintf(line, sizeof(line), "disk%u: %s \"%s\", %s, serial %s%s%s%s", n, bus[d->bus], d->model, size,
              serial ? "..." : "unknown", serial > 4 ? d->serial + serial - 4 : d->serial,
              d->flags & DISK_F_SYSTEM ? ", the system disk" : "", d->flags & DISK_F_READONLY ? ", write protected" : "");
    say(line);

    const struct blockdev *view = disk_view(d->id);
    if (!view) { say("  gone"); return; }
    struct gpt_io io = { .read = view_read, .ctx = (void *)view, .sector_size = d->sector_size, .sectors = d->sectors };
    disk_scan(&io, s, t, buf);
    if (s->table == SCAN_NO_TABLE)
        ksnprintf(line, sizeof(line), "  no partition table%s%s%s%s%s%s", s->whole ? ", whole disk: " : "",
                  scan_fs_name(s->whole), s->whole_label[0] ? " \"" : "", s->whole_label, s->whole_label[0] ? "\"" : "",
                  s->whole_windows ? ", holds Windows or its boot files" : "");
    else
        ksnprintf(line, sizeof(line), "  %s", s->table == SCAN_GPT ? "GPT" : s->table == SCAN_MBR ? "MBR" :
                  s->table == SCAN_BAD_TABLE ? "partition table damaged or not supported" : "cannot be read");
    say(line);
    for (unsigned p = 0; p < s->nparts; p++) {
        const struct scan_part *e = &s->part[p];
        size_text(size, sizeof(size), e->sectors, d->sector_size);
        ksnprintf(line, sizeof(line), "  part %u: %s, %s%s%s%s%s%s%s%s", p + 1, scan_kind_name(e->kind), size,
                  e->fs ? ", " : "", scan_fs_name(e->fs), e->label[0] ? " \"" : "", e->label, e->label[0] ? "\"" : "",
                  e->windows_install ? ", holds Windows or its boot files" : e->windows_boot ? ", holds Windows boot files" : "",
                  e->active ? ", marked bootable" : "");
        say(line);
        list_names(&io, s, e, buf, say);
    }
    if (!s->locks) say("  not locked: no operating system found; installing here would erase everything listed");
    else {
        ksnprintf(line, sizeof(line), "  LOCKED:%s%s%s%s%s%s%s",
                  s->locks & LOCK_EFI ? " [EFI partition]" : "", s->locks & LOCK_WINDOWS ? " [Windows]" : "",
                  s->locks & LOCK_LINUX ? " [Linux]" : "", s->locks & LOCK_BOOTABLE ? " [bootable partition]" : "", s->locks & LOCK_OTHER_OS ? " [other system or RAID]" : "",
                  s->locks & LOCK_UNREADABLE ? " [read error]" : "", s->locks & LOCK_UNKNOWN ? " [not understood]" : "");
        say(line);
    }
}

static void report_all(say_fn say)
{
    struct disk_scan *s = kmalloc(sizeof(*s));
    struct gpt_table *t = kmalloc(sizeof(*t));
    void *buf = kmalloc(DISK_IO_BYTES);
    struct disk_info d;
    unsigned n = 0;
    if (s && t && buf)
        for (; !disk_info_at(n, &d); n++) report(n, &d, s, t, buf, say);
    else say("out of memory");
    if (s && t && buf && !n)
        say("no disk found (a SATA or NVMe controller in RAID mode hides its disks: AHCI mode)");
    char done[48];
    ksnprintf(done, sizeof(done), "listing finished, %u disk%s", n, n == 1 ? "" : "s");
    say(done);
    kfree(buf);
    kfree(t);
    kfree(s);
}

static void to_log(const char *line) { kprintf("[disks] %s\n", line); }
static void to_terminal(const char *line) { printf("%s\n", line); }

void disks_report_log(void) { report_all(to_log); }

APP_DEFINE(lsdisk, "", "list the disks and what is on them (read only)", CMD_ROOT, 0)
{
    report_all(to_terminal);
    return 0;
}
