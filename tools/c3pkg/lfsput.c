/* lfsput: copy a file from the host into a MeoOS data disk image (littlefs), for tests and first setup.
 *
 *     lfsput <disk.img> <host file> </path/on/the/disk>
 *
 * Missing directories are created. An image without a filesystem is formatted first, exactly as the system does
 * at boot. Do not run it while a virtual machine is using the image. The geometry must match fs/vfs.c and the
 * block driver: 4096-byte blocks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "lfs.h"

#define BLOCK 4096
static int img;

static int bd_read(const struct lfs_config *c, lfs_block_t b, lfs_off_t off, void *buf, lfs_size_t n)
{
    return pread(img, buf, n, (off_t)b * BLOCK + off) == (ssize_t)n ? 0 : LFS_ERR_IO;
}
static int bd_prog(const struct lfs_config *c, lfs_block_t b, lfs_off_t off, const void *buf, lfs_size_t n)
{
    return pwrite(img, buf, n, (off_t)b * BLOCK + off) == (ssize_t)n ? 0 : LFS_ERR_IO;
}
static int bd_erase(const struct lfs_config *c, lfs_block_t b) { return 0; }
static int bd_sync(const struct lfs_config *c) { return fsync(img) ? LFS_ERR_IO : 0; }

int main(int argc, char **argv)
{
    if (argc != 4 || argv[3][0] != '/') { fprintf(stderr, "usage: lfsput <disk.img> <host file> </path/on/the/disk>\n"); return 2; }
    struct stat st;
    img = open(argv[1], O_RDWR);
    if (img < 0 || fstat(img, &st) || st.st_size < 16 * BLOCK) { fprintf(stderr, "lfsput: cannot use %s\n", argv[1]); return 1; }
    struct lfs_config cfg = {
        .read = bd_read, .prog = bd_prog, .erase = bd_erase, .sync = bd_sync,
        .read_size = 16, .prog_size = 16, .block_size = BLOCK, .block_count = (lfs_size_t)(st.st_size / BLOCK),
        .block_cycles = 500, .cache_size = 256, .lookahead_size = 32, .name_max = 63,
    };
    lfs_t lfs;
    if (lfs_mount(&lfs, &cfg)) {
        if (lfs_format(&lfs, &cfg) || lfs_mount(&lfs, &cfg)) { fprintf(stderr, "lfsput: cannot format %s\n", argv[1]); return 1; }
    }
    FILE *in = fopen(argv[2], "rb");
    if (!in) { fprintf(stderr, "lfsput: cannot read %s\n", argv[2]); return 1; }
    char path[256];
    snprintf(path, sizeof(path), "%s", argv[3]);
    for (char *p = path + 1; (p = strchr(p, '/')) != NULL; p++) {
        *p = 0;
        int r = lfs_mkdir(&lfs, path);
        if (r && r != LFS_ERR_EXIST) { fprintf(stderr, "lfsput: mkdir %s: %d\n", path, r); return 1; }
        *p = '/';
    }
    lfs_file_t f;
    int r = lfs_file_open(&lfs, &f, path, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC);
    static char buf[65536];
    size_t n, total = 0;
    while (!r && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (lfs_file_write(&lfs, &f, buf, (lfs_size_t)n) != (lfs_ssize_t)n) r = LFS_ERR_IO;
        total += n;
    }
    if (!r) r = lfs_file_close(&lfs, &f);
    if (!r) r = lfs_unmount(&lfs);
    if (r) { fprintf(stderr, "lfsput: write %s: %d\n", path, r); return 1; }
    printf("%s: %s (%zu bytes)\n", argv[1], path, total);
    return 0;
}
