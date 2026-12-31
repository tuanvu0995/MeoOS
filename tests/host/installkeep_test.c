/* Host test of what the installer puts into a new data volume (lib/installfiles.c) and of the reinstallation that
 * keeps the files (lib/installkeep.c, install_rewrite() of lib/installwrite.c), on a sparse disk file. */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "installwrite.h"
#include "installkeep.h"
#include "installfiles.h"
#include "test.h"

#define KEY "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA owner\n"

static FILE *disk;
static uint64_t sectors;
static struct install_layout kept;              /* while 'watch': what may not be written lies outside */
static bool watch;
static unsigned strays;
static long writes_left = -1;

static int d_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    if (lba >= sectors || count > sectors - lba || fseeko(disk, (off_t)lba * 512, SEEK_SET)) return -5;
    size_t got = fread(buf, 512, count, disk);
    memset((uint8_t *)buf + got * 512, 0, (size_t)(count - got) * 512);
    return 0;
}
static bool within(const struct install_range *r, uint64_t lba, uint32_t count)
{
    return lba >= r->first && lba + count <= r->first + r->sectors;
}
static int d_write(void *ctx, uint64_t lba, const void *buf, uint32_t count)
{
    if (lba >= sectors || count > sectors - lba || !writes_left) return -5;
    if (writes_left > 0) writes_left--;
    if (watch && !within(&kept.esp, lba, count) && !within(&kept.state, lba, count) &&
        !within(&kept.slot[0], lba, count) && !within(&kept.slot[1], lba, count))
        strays++;
    if (fseeko(disk, (off_t)lba * 512, SEEK_SET) || fwrite(buf, 512, count, disk) != count) return -5;
    return 0;
}
static int d_sync(void *ctx) { return fflush(disk) ? -5 : 0; }
static struct gpt_io io = { d_read, d_write, d_sync, NULL, 512, 0 };

/* the data partition as the library's device */
static struct install_range data;
static int b_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    return d_read(NULL, data.first + block * 8, buf, count * 8) ? SENFS_ERR_IO : 0;
}
static int b_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    return d_write(NULL, data.first + block * 8, buf, count * 8) ? SENFS_ERR_IO : 0;
}
static int b_flush(void *ctx) { return d_sync(NULL) ? SENFS_ERR_IO : 0; }
static uint64_t b_size(void *ctx) { return data.sectors / 8; }
static const struct senfs_bdev bdev = { .read = b_read, .write = b_write, .flush = b_flush, .size = b_size,
                                        .max_blocks = 1 };
static void *m_alloc(void *ctx, size_t n) { return malloc(n); }
static void m_free(void *ctx, void *p) { free(p); }
static const struct senfs_mem mem = { .alloc = m_alloc, .free = m_free };

static const char *keys = KEY;
static int format(void *ctx, uint64_t first, uint64_t n)
{
    data = (struct install_range){ first, n };
    struct senfs_mkfs_opts f = { .label = "MeoOS" };
    int r = senfs_mkfs(&bdev, &mem, &f);
    return r ? r : install_files(&bdev, &mem, keys, 1);
}

static uint8_t image[300000];
static int bytes_read(void *ctx, uint32_t at, void *buf, uint32_t len)
{
    memcpy(buf, (const uint8_t *)ctx + at, len);
    return 0;
}

/* The mode of the file at 'path' and, for a file, its bytes; 0: not there */
static uint32_t look(const char *path, char *text, size_t max)
{
    struct senfs_mount_opts o = { .flags = SENFS_MOUNT_RDONLY };
    struct senfs *fs;
    if (senfs_mount(&bdev, &mem, &o, &fs)) return 0;
    uint64_t ino = SENFS_ROOT_INO;
    struct senfs_attr a = { 0 };
    while (*path) {
        const char *end = strchr(path, '/');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        if (senfs_lookup(fs, ino, path, n, &ino)) { senfs_unmount(fs); return 0; }
        path += n + (end != NULL);
    }
    if (senfs_getattr(fs, ino, &a) || a.uid || a.gid) a.mode = 0;
    if (text) {
        size_t got = 0;
        if (senfs_read(fs, ino, 0, text, max - 1, &got)) got = 0;
        text[got] = 0;
    }
    senfs_unmount(fs);
    return a.mode & 07777;
}

/* A file of the person's on the data volume */
static void write_own_file(void)
{
    struct senfs_mount_opts o = { 0 };
    struct senfs *fs;
    uint64_t ino;
    struct senfs_attr a = { .mode = SENFS_S_IFREG | 0644 };
    CHECK(!senfs_mount(&bdev, &mem, &o, &fs));
    CHECK(!senfs_tx_begin(fs) && !senfs_create(fs, SENFS_ROOT_INO, "work", 4, &a, NULL, 0, &ino) &&
          !senfs_write(fs, ino, 0, "months of work", 14) && !senfs_tx_commit(fs));
    senfs_unmount(fs);
}

static struct install_keep_work kw;
static struct install_layout l;
static bool can(void) { return install_can_keep(&io, sizeof(image), &mem, &kw, &l); }

int main(void)
{
    static struct gpt_table table, copy;
    static uint8_t work[INSTALL_WORK], saved[512];
    char name[] = "/tmp/installkeep.XXXXXX", text[256];
    int fd = mkstemp(name);
    disk = fd < 0 ? NULL : fdopen(fd, "w+b");
    if (!disk) return 2;
    unlink(name);
    sectors = io.sectors = 17ull * 1000000000 / 512;
    if (ftruncate(fileno(disk), (off_t)sectors * 512)) return 2;
    memset(image, 0x5a, sizeof(image));
    struct install_source src = { .loader = { .size = sizeof(image) - 4096, .read = bytes_read, .ctx = image + 4096 },
                                  .image = { .size = sizeof(image), .read = bytes_read, .ctx = image },
                                  .version = 7, .guid = { { 1 }, { 2 }, { 3 }, { 4 }, { 5 }, { 6 }, { 7 } },
                                  .serial = 7, .ram_bytes = 4ull << 30, .format = format };

    SECTION("a build without a key");
    keys = "";
    CHECK(!install_write(&io, &src, &table, work));
    CHECK(look("var/upd", NULL, 0) == 0755);
    CHECK(!look("root", NULL, 0) && !look("etc", NULL, 0) && !look("etc/services.off", NULL, 0));

    SECTION("the owner's key");
    keys = KEY;
    CHECK(!install_write(&io, &src, &table, work));
    CHECK(look("root", NULL, 0) == 0700 && look("root/.ssh", NULL, 0) == 0700);
    CHECK(look("root/.ssh/authorized_keys", text, sizeof(text)) == 0600 && !strcmp(text, KEY));
    CHECK(look("etc/ssh/sshd_config", text, sizeof(text)) == 0644 &&
          !strcmp(text, "PasswordAuthentication no\nPermitRootLogin prohibit-password\n"));
    CHECK(look("etc/services.off", text, sizeof(text)) == 0644 && !strcmp(text, "+sshd\n"));
    CHECK(look("var/upd", NULL, 0) == 0755);

    SECTION("a reinstallation that keeps the files");
    write_own_file();
    CHECK(can());
    CHECK(l.data.first == data.first && l.data.sectors == data.sectors);
    memset(image, 0xa5, sizeof(image));
    src.version = 8;
    src.format = NULL;                          /* not asked for */
    kept = l;
    watch = true;
    CHECK(!install_rewrite(&io, &src, &l, work));
    watch = false;
    CHECK(!strays);                             /* not the table, not the swap area, not the data */
    CHECK(look("work", text, sizeof(text)) == 0644 && !strcmp(text, "months of work"));
    CHECK(!d_read(NULL, l.slot[0].first, work, 8) && work[0] == 0xa5);
    CHECK(can());

    SECTION("cut off, then run again");
    for (long at = 0; at < 40; at += 3) {
        writes_left = at;
        kept = l;
        watch = true;
        int r = install_rewrite(&io, &src, &l, work);
        watch = false;
        writes_left = -1;
        if (!r) break;
        CHECK(can());
    }
    CHECK(!install_rewrite(&io, &src, &l, work) && !strays && can());

    SECTION("not offered");
    CHECK(gpt_read(&io, &table, work) == GPT_OK);
    struct install_layout good = l;
    copy = table;                               /* a data partition of another type */
    copy.part[5].type[0] ^= 1;
    CHECK(!gpt_write(&io, &copy, work) && !can());
    copy = table;                               /* another name */
    copy.part[5].name[0] = 'X';
    CHECK(!gpt_write(&io, &copy, work) && !can());
    copy = table;                               /* a partition more */
    static const uint8_t other[16] = { 9 }, guid[16] = { 8 };
    copy.part[5].last -= 4096;
    CHECK(!gpt_add(&copy, other, guid, copy.part[5].last + 1, copy.part[5].last + 2048, "other"));
    CHECK(!gpt_write(&io, &copy, work) && !can());
    CHECK(!gpt_write(&io, &table, work) && can());
    /* a data partition without its volume: every superblock */
    static uint8_t zeros[1u << 20], head[1u << 20], mid[1u << 20];
    uint64_t middle = good.data.first + good.data.sectors / 8 / 2 * 8;
    CHECK(!d_read(NULL, good.data.first, head, 2048) && !d_read(NULL, middle, mid, 2048));
    CHECK(!d_write(NULL, good.data.first, zeros, 2048) && !d_write(NULL, middle, zeros, 2048) && !can());
    CHECK(!d_write(NULL, good.data.first, head, 2048) && !d_write(NULL, middle, mid, 2048) && can());
    /* a system partition that holds somebody else's loader */
    struct espfs_file foreign[] = { { "EFI/BOOT/BOOTX64.EFI", 10, NULL, NULL }, { "EFI/OTHER/GRUB.EFI", 10, NULL, NULL } };
    CHECK(!espfs_write(&io, good.esp.first, good.esp.sectors, foreign, 2, 1, work) && !can());
    CHECK(!d_read(NULL, good.esp.first, saved, 1));
    (void)saved;
    return test_end("installkeep_test");
}
