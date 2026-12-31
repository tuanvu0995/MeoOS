/* The disks of tools/install-test.py, made on the build host: the install stick the test starts from (the boot
 * stick's layout, without system slots, with a signed system image and a real SenFS volume), a disk like the one an installation may take (an EFI system
 * partition with another system's loader and an NTFS volume of data) and a disk Windows starts from.
 *
 *   mktestdisks stick <kernel file> <signed image> <image> | data <image> | windows <image> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "installwrite.h"
#include "senfs.h"

#define SECTORS 16777216u               /* 8 GiB, sparse */
#define ESP_SECTORS 131072u

static FILE *file;
static uint8_t *disk;               /* the first DATA_END sectors in memory, for the builders of ntfs_img.h */
#define DATA_END 65536u

#include "../tests/host/ntfs_img.h"

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    if (fseeko(file, (off_t)lba * 512, SEEK_SET)) return -5;
    size_t got = fread(buf, 512, count, file);
    memset((uint8_t *)buf + got * 512, 0, (size_t)(count - got) * 512);
    return 0;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    return fseeko(file, (off_t)lba * 512, SEEK_SET) || fwrite(buf, 512, count, file) != count ? -5 : 0;
}
static int d_sync(void *ctx) { return fflush(file) ? -5 : 0; }
static struct gpt_io io = { d_read, d_write, d_sync, NULL, 512, SECTORS };

/* ---- the SenFS volume of the system disk ---- */
static uint64_t vol_first, vol_sectors;
static int s_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    return d_read(ctx, vol_first + block * 8, buf, count * 8) ? SENFS_ERR_IO : 0;
}
static int s_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    return d_write(ctx, vol_first + block * 8, buf, count * 8) ? SENFS_ERR_IO : 0;
}
static int s_flush(void *ctx) { return d_sync(ctx) ? SENFS_ERR_IO : 0; }
static uint64_t s_size(void *ctx) { return vol_sectors / 8; }
static void *s_alloc(void *ctx, size_t n) { return malloc(n); }
static void s_free(void *ctx, void *p) { free(p); }
static int format(void *ctx, uint64_t first, uint64_t sectors)
{
    vol_first = first;
    vol_sectors = sectors;
    struct senfs_bdev b = { .read = s_read, .write = s_write, .flush = s_flush, .size = s_size, .max_blocks = 8 };
    struct senfs_mem m = { .alloc = s_alloc, .free = s_free };
    struct senfs_mkfs_opts o = { .now = (int64_t)time(NULL) * 1000000000 };
    strcpy(o.label, "MeoOS");
    return senfs_mkfs(&b, &m, &o);
}

static int file_read(void *ctx, uint32_t at, void *buf, uint32_t len)
{
    return fseek(ctx, (long)at, SEEK_SET) || fread(buf, 1, len, ctx) != len ? -5 : 0;
}

static struct espfs_file file_of(const char *path, const char *name)
{
    FILE *f = fopen(name, "rb");
    if (!f || fseek(f, 0, SEEK_END)) exit(2);
    return (struct espfs_file){ path, (uint32_t)ftell(f), file_read, f };
}

/* ---- the two other disks ---- */
static const uint8_t esp[16] = { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11, 0xba, 0x4b, 0, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b };
static const uint8_t basic[16] = { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44, 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 };

static void item(uint8_t *e, const char *name, uint8_t attr, unsigned cluster)
{
    memcpy(e, name, 11);
    e[11] = attr;
    p16(e + 26, cluster);
}

/* A FAT16 EFI system partition of 8192 sectors: EFI/BOOT/BOOTX64.EFI and, in EFI/<vendor>, its files */
static void efi_partition(uint8_t *b, const char *vendor, const char *first, const char *second)
{
    p16(b + 11, 512); b[13] = 1; p16(b + 14, 1); b[16] = 1; p16(b + 17, 512); p16(b + 19, 8192); p16(b + 22, 32);
    memcpy(b + 54, "FAT16   ", 8); p16(b + 510, 0xAA55);
    for (int c = 2; c < 6; c++) p16(b + 512 + 2 * c, 0xFFFF);
    uint8_t *root = b + 33 * 512, *efi = b + 65 * 512, *boot = b + 66 * 512, *own = b + 67 * 512;
    item(root, "EFI        ", 0x10, 2);
    item(efi, "BOOT       ", 0x10, 3);
    item(boot, "BOOTX64 EFI", 0x20, 0);
    item(efi + 32, vendor, 0x10, 4);
    item(own, first, 0x20, 0);
    item(own + 32, second, 0x20, 0);
}

static int other_disk(bool windows)
{
    static struct gpt_table t;
    static uint8_t work[4096], uid[16] = { 7 };
    disk = calloc(DATA_END, 512);
    uid[1] = windows;
    if (!disk || gpt_new(&io, &t, uid) || gpt_add(&t, esp, uid, 2048, 2048 + 8191, "EFI") ||
        gpt_add(&t, basic, uid, 18432, 18432 + 8191, "data") || gpt_write(&io, &t, work))
        return 1;
    if (windows) efi_partition(disk + 2048 * 512, "MICROS~1   ", "BOOTMGFWEFI", "BCD        ");
    else efi_partition(disk + 2048 * 512, "FEDORA     ", "GRUBX64 EFI", "SHIMX64 EFI");
    ntfs_volume(18432, windows ? "WINDOWS" : "DATA", windows ? "Windows" : "Games", NULL);
    return d_write(NULL, 2048, disk + 2048 * 512, 8192) || d_write(NULL, 18432, disk + 18432 * 512, 8192);
}

static int stick(const char *kernel, const char *image)
{
    static struct gpt_table t;
    static uint8_t work[ESPFS_BUF], guid[16] = { 0x5e, 1 }, esp_guid[16] = { 0x5e, 2 }, data_guid[16] = { 0x5e, 3 };
    struct espfs_file files[] = {
        file_of("EFI/BOOT/BOOTX64.EFI", kernel),
        file_of("SENOS/SYSTEM.UPD", image),
        { "SENOS/KERNEL.LOG", 4096u << 10, 0, 0 },
    };
    uint64_t data = 2048 + ESP_SECTORS;
    if (gpt_new(&io, &t, guid) || gpt_add(&t, install_type_esp, esp_guid, 2048, data - 1, "EFI system") ||
        gpt_add(&t, install_type_data, data_guid, data, SECTORS - 2049, "MeoOS data") || gpt_write(&io, &t, work) ||
        espfs_write(&io, 2048, ESP_SECTORS, files, 3, 1, work))
        return 1;
    return format(NULL, data, SECTORS - 2048 - data) != 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    bool usb = !strcmp(argv[1], "stick") && argc == 5;
    const char *image = argv[usb ? 4 : 2];
    file = fopen(image, "w+b");
    if (!file || ftruncate(fileno(file), (off_t)SECTORS * 512)) return 2;
    int r = usb ? stick(argv[2], argv[3]) : other_disk(!strcmp(argv[1], "windows"));
    fclose(file);
    if (r) fprintf(stderr, "mktestdisks: %d\n", r);
    return r != 0;
}
