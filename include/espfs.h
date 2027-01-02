/* A fresh FAT32 system partition with the files a firmware and the kernel need (lib/espfs.c,
 * docs/system/installer-design.md). The kernel side of tools/mkesp.py: 512-byte sectors, one sector per cluster, 8.3
 * names. No heap and no kernel services, so it is tested on the build host (tests/host/espfs_test.c). */
#pragma once
#include "gpt.h"

#define ESPFS_FILES_MAX  8
#define ESPFS_BUF        4096u          /* bytes of work memory */

struct espfs_file {
    const char *path;                   /* "EFI/BOOT/BOOTX64.EFI": upper case 8.3 names, one or two folders */
    uint32_t    size;                   /* bytes */
    /* len bytes at 'at' of the file into buf, 0 or a negative error. NULL: the file is zeros. */
    int       (*read)(void *ctx, uint32_t at, void *buf, uint32_t len);
    void       *ctx;
};

/* Format sectors [first, first + sectors) of the drive and write the files. Every sector of both FATs, of the
 * folders and of the files is written, so nothing of an earlier volume shows through. serial: the volume's
 * number. buf: ESPFS_BUF bytes. 0, -EINVAL (-22: a bad name, too many files, a partition too small or too large
 * for one sector per cluster), -ENOSPC (-28), or the drive's error. Does not sync. */
int espfs_write(const struct gpt_io *io, uint64_t first, uint64_t sectors, const struct espfs_file *files,
                unsigned nfiles, uint32_t serial, void *buf);

/* Compare a volume espfs_write() made with what it would write again: every sector it wrote. serial: as given
 * then. buf: 2 * ESPFS_BUF bytes. 0, -EIO (-5: a byte differs or cannot be read), or what a source's read()
 * said. */
int espfs_check(const struct gpt_io *io, uint64_t first, uint64_t sectors, const struct espfs_file *files,
                unsigned nfiles, uint32_t serial, void *buf);
