/* What is on a disk: its partition table, its partitions and whether an operating system lives there
 * (lib/diskscan.c, docs/drivers/internal-disks.md). Only reads. No heap and no kernel services, so the same code is
 * tested on the build host (tests/host/diskscan_test.c).
 *
 * The disks are somebody else's: every field is checked, and what cannot be read or understood counts against
 * using the disk. */
#pragma once
#include "gpt.h"

#define SCAN_PARTS  GPT_MAX_PARTS

enum scan_table { SCAN_NO_TABLE, SCAN_GPT, SCAN_MBR, SCAN_BAD_TABLE, SCAN_UNREADABLE };

/* What a partition is for, from its type in the table */
enum scan_kind {
    KIND_OTHER, KIND_ESP, KIND_MS_RESERVED, KIND_MS_DATA, KIND_MS_RECOVERY, KIND_MS_DYNAMIC,
    KIND_LINUX, KIND_LINUX_SWAP, KIND_MEOOS, KIND_EXTENDED, KIND_OTHER_OS, KIND_MEOOS_SYSTEM,
};

/* What its first sectors say is in it */
enum scan_fs { FS_UNKNOWN, FS_EMPTY_START, FS_FAT, FS_NTFS, FS_BITLOCKER, FS_EXFAT, FS_EXT, FS_LUKS, FS_XFS, FS_BTRFS, FS_RAID, FS_REFS };

#define SCAN_LABEL 33           /* bytes of a volume label, with the terminating 0 */

/* Why a disk must not be erased. Any bit set: locked. */
enum {
    LOCK_EFI        = 1u,       /* an EFI system partition */
    LOCK_WINDOWS    = 2u,       /* a Windows installation or boot files, a recovery or dynamic disk partition,
                                 * BitLocker or ReFS. NTFS with only data on it does not lock. */
    LOCK_LINUX      = 4u,       /* a partition or file system of Linux */
    LOCK_UNREADABLE = 8u,       /* a sector needed to decide could not be read */
    LOCK_UNKNOWN    = 16u,      /* a damaged, newer or oversized partition table, or an extended partition */
    LOCK_OTHER_OS   = 32u,      /* Apple, BSD or another system, or a member of a RAID set */
    LOCK_BOOTABLE   = 64u,      /* an MBR partition marked as the one to start from */
};

struct scan_part {
    uint64_t first, sectors;
    enum scan_kind kind;
    enum scan_fs fs;
    bool active;                /* MBR: the entry is marked active */
    bool windows_boot;          /* an EFI system partition with a Microsoft directory under EFI */
    bool windows_install;       /* NTFS whose root directory holds Windows or its boot files */
    char label[SCAN_LABEL];     /* of the volume, printable ASCII, empty if it has none */
};

struct disk_scan {
    enum scan_table table;      /* SCAN_NO_TABLE: parts is empty, whole is what sector 0 onwards holds */
    enum scan_fs whole;
    bool whole_windows;         /* as windows_install and label, for a file system without a table */
    char whole_label[SCAN_LABEL];
    unsigned locks;             /* LOCK_* */
    unsigned nparts;
    struct scan_part part[SCAN_PARTS];
};

/* NTFS: the root directory is read to tell a data volume from one with Windows on it. A volume whose root
 * cannot be read and understood completely locks the disk.
 *
 * io: the disk; write and sync are not used and may be NULL. table and buf (DISK_IO_BYTES or io->sector_size,
 * whichever is larger) are work memory. */
void disk_scan(const struct gpt_io *io, struct disk_scan *out, struct gpt_table *table, void *buf);

/* ---- listing, for the person who has to choose a disk ---- */

/* One name on a partition, printable ASCII ('?' for the rest). Paths are from the partition's root. */
typedef void (*scan_name_fn)(void *ctx, const char *path, bool dir);

/* What an EFI system partition holds that can start a system */
struct scan_esp {
    bool bootmgfw;              /* Windows Boot Manager, bootmgfw.efi anywhere */
    bool bcd;                   /* a boot configuration, a file BCD anywhere */
    bool fallback;              /* a loader in EFI/BOOT, which a firmware starts without being told */
    bool microsoft;             /* a folder EFI/Microsoft */
};

/* Names of partition p of s: an EFI system partition gives its top entries, every .efi file and every BCD, and
 * fills *esp; an NTFS partition gives the entries of its root directory. Other partitions give nothing.
 * False: it could not be read and understood completely, so names may be missing. */
bool disk_list_part(const struct gpt_io *io, struct disk_scan *s, const struct scan_part *p, void *buf,
                    scan_name_fn fn, void *ctx, struct scan_esp *esp);

/* The bytes in use of a volume in sectors [first, first + count), as the file system itself counts them: NTFS,
 * ext, exFAT, FAT16, FAT32, XFS and btrfs. False: not such a volume, or it cannot be told. s: only its locks are
 * written. buf: as for disk_scan(). */
bool disk_used(const struct gpt_io *io, struct disk_scan *s, enum scan_fs fs, uint64_t first, uint64_t count,
               void *buf, uint64_t *bytes);

/* Read a whole file of the FAT volume in sectors [first, first + sectors) into out. path: "EFI/BOOT/NAME.EFI",
 * compared without case. 0 with *size set, -2 no such file, -5 not read or not understood, -28 it has more
 * than max bytes. s: only its locks are written. buf: as for disk_scan(). */
int disk_file_load(const struct gpt_io *io, struct disk_scan *s, uint64_t first, uint64_t sectors, const char *path,
                   void *out, uint32_t max, uint32_t *size, void *buf);

const char *scan_kind_name(enum scan_kind k);
const char *scan_fs_name(enum scan_fs f);
