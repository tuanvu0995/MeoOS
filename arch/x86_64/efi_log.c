/* The log files of the UEFI stage (docs/platforms/pc-boot.md), written through the firmware's file protocol into files
 * that tools/mkesp.py made at their full size: nothing is created or grown, so the FAT stays as it is.
 *
 *   \SENOS\LAST.LOG   a copy of KERNEL.LOG as the previous boot left it, taken before this boot writes it
 *   \SENOS\RAM.LOG    the previous boot's log from RAM, where the firmware kept it over a warm restart
 *   \SENOS\BOOT.LOG   the steps of this stage, rewritten after each
 *
 * Every failure is silent: a stick without these files boots all the same. Built like efi.c: position
 * independent, no global variable. */
#pragma GCC visibility push(hidden)
#include "efi.h"
#include "bootlog.h"

#define SECTOR 512u
#define LOG_PIECE (64u << 10)
#define MODE_READ_WRITE 3ull
enum { ALLOCATE_ADDRESS = 2 };

struct efi_file {
    uint64_t revision;
    efi_status (EFIAPI *open)(struct efi_file *, struct efi_file **, const uint16_t *, uint64_t mode, uint64_t attr);
    efi_status (EFIAPI *close)(struct efi_file *);
    void *remove;
    efi_status (EFIAPI *read)(struct efi_file *, uint64_t *size, void *buf);
    efi_status (EFIAPI *write)(struct efi_file *, uint64_t *size, const void *buf);
    efi_status (EFIAPI *get_position)(struct efi_file *, uint64_t *pos);
    efi_status (EFIAPI *set_position)(struct efi_file *, uint64_t pos);
};
struct efi_fs { uint64_t revision; efi_status (EFIAPI *open_volume)(struct efi_fs *, struct efi_file **root); };

static const struct efi_guid GUID_FILE_SYSTEM =
    { 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };

/* An existing file, open for writing, and its size; NULL if there is none */
static struct efi_file *open_file(struct efi_file *root, const uint16_t *name, uint64_t *size)
{
    struct efi_file *f = NULL;
    if (!root || EFI_ERROR(root->open(root, &f, name, MODE_READ_WRITE, 0)) || !f) return NULL;
    *size = 0;
    if (EFI_ERROR(f->set_position(f, ~0ull)) || EFI_ERROR(f->get_position(f, size)) || EFI_ERROR(f->set_position(f, 0))) {
        f->close(f);
        return NULL;
    }
    return f;
}

/* Put text at the start of a file and end it with zeros (to the end of that sector at least) */
static void put_file(struct efi_file *root, const uint16_t *name, const char *a, uint64_t na, const char *b, uint64_t nb)
{
    uint64_t size, n;
    char zeros[SECTOR];
    struct efi_file *f = open_file(root, name, &size);
    if (!f) return;
    for (unsigned i = 0; i < SECTOR; i++) zeros[i] = 0;
    n = na < size ? na : size;
    if (n) f->write(f, &n, a);
    size -= n;
    n = nb < size ? nb : size;
    if (n) f->write(f, &n, b);
    size -= n;
    n = SECTOR - (na + nb) % SECTOR;
    if (n > size) n = size;
    if (n) f->write(f, &n, zeros);
    f->close(f);
}

/* The two parts of a log ring, oldest first */
static void put_ring(struct efi_file *root, const uint16_t *name, const void *area)
{
    const struct bootlog_hdr *h = area;
    const char *ring = (const char *)area + sizeof(*h);
    uint64_t n = h->written < h->capacity ? h->written : h->capacity;
    uint64_t at = (h->written - n) % h->capacity, first = n < h->capacity - at ? n : h->capacity - at;
    put_file(root, name, ring + at, first, ring, n - first);
}

static void keep_kernel_log(struct efi_boot_services *bs, struct efi_file *root)
{
    uint64_t size, got, buf = 0, n = 0;
    struct efi_file *f = open_file(root, u"\\SENOS\\KERNEL.LOG", &size);
    if (!f) return;
    if (size && size <= (16u << 20) && !EFI_ERROR(bs->allocate_pages(ALLOCATE_ANY, EFI_LOADER_DATA, (size + 0xfff) >> 12, &buf))) {
        /* in pieces, up to the zero that ends the text: most of the file is empty, and firmware reads slowly */
        for (uint64_t at = 0; at < size && n == at; at += got) {
            got = size - at < LOG_PIECE ? size - at : LOG_PIECE;
            if (EFI_ERROR(f->read(f, &got, (char *)buf + at)) || !got) break;
            while (n < at + got && ((const char *)buf)[n]) n++;
        }
    }
    f->close(f);
    if (buf) put_file(root, u"\\SENOS\\LAST.LOG", (const char *)buf, n, NULL, 0);
}

/* A line of this stage: into the log area (the kernel continues it) and, after it, into BOOT.LOG */
void efi_log_line(struct efi_log *log, const char *text, const char *hex_label, uint64_t value)
{
    if (!log->area) return;
    for (const char *p = "[efi] "; *p; p++) bootlog_area_putc(log->area, *p);
    for (; *text; text++) bootlog_area_putc(log->area, *text);
    if (hex_label) {
        for (const char *p = hex_label; *p; p++) bootlog_area_putc(log->area, *p);
        bool seen = false;
        for (int shift = 60; shift >= 0; shift -= 4) {
            unsigned d = value >> shift & 15;
            if (d || seen || !shift) { bootlog_area_putc(log->area, (char)(d < 10 ? '0' + d : 'a' + d - 10)); seen = true; }
        }
    }
    bootlog_area_putc(log->area, '\n');
    bootlog_area_flush(log->area, BOOTLOG_SIZE);
    put_ring(log->root, u"\\SENOS\\BOOT.LOG", log->area);
}

/* Before anything else: find a home for this boot's log, keep the previous boot's, and open the stick */
void efi_log_start(struct efi_boot_services *bs, efi_handle device, struct efi_log *log)
{
    static const uint64_t home[] = { 0x04000000, 0x08000000, 0x10000000 };
    struct efi_fs *fs;
    log->area = NULL;
    log->root = NULL;
    if (device && !EFI_ERROR(bs->handle_protocol(device, &GUID_FILE_SYSTEM, (void **)&fs)) && fs &&
        EFI_ERROR(fs->open_volume(fs, &log->root))) log->root = NULL;
    static const char runs[] = "[efi] the stage runs\n";       /* first of all, before the larger files */
    put_file(log->root, u"\\SENOS\\BOOT.LOG", runs, sizeof(runs) - 1, NULL, 0);
    keep_kernel_log(bs, log->root);
    for (unsigned i = 0; i < sizeof(home) / sizeof(home[0]) && !log->area; i++) {
        uint64_t at = home[i];
        if (!EFI_ERROR(bs->allocate_pages(ALLOCATE_ADDRESS, EFI_LOADER_DATA, BOOTLOG_SIZE >> 12, &at)))
            log->area = (void *)at;
    }
    if (!log->area) return;
    if (bootlog_area_valid(log->area, BOOTLOG_SIZE)) put_ring(log->root, u"\\SENOS\\RAM.LOG", log->area);
    else {
        static const char none[] = "no log of an earlier boot was found in RAM\n";
        put_file(log->root, u"\\SENOS\\RAM.LOG", none, sizeof(none) - 1, NULL, 0);
    }
    bootlog_area_init(log->area, BOOTLOG_SIZE);
}
