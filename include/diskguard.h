/* What is on a disk that is about to be erased, and which disk must be kept (lib/diskguard.c,
 * docs/system/disks-design.md 6). Nothing here refuses a disk for what it holds: it is what the warnings are made of.
 * No heap and no kernel services: the disk is the read callback of struct gpt_io, so every case is tested on the
 * build host (tests/host/diskguard_test.c). Only reads; write and sync may be NULL. */
#pragma once
#include "diskscan.h"

#define GUARD_BUF       (64u << 10)     /* bytes of work memory */

/* What an erase of the drive would destroy, from what disk_scan() found */
#define GUARD_ESP_MAX_BYTES (512ull << 20)     /* a larger EFI system partition is a system's */

enum erase_lock { ERASE_ALLOWED, ERASE_OS, ERASE_UNREADABLE, ERASE_NOT_UNDERSTOOD };

enum erase_lock guard_erase_lock(const struct disk_scan *s, uint32_t sector_size);
/* The whole answer for one drive: guard_erase_lock(), and what only the disk itself can tell. A FAT volume with
 * boot files is an operating system's (ERASE_OS). A disk without a partition table is ERASE_ALLOWED (nothing to
 * warn of) only with FAT, exFAT, NTFS or SenFS on it, or with nothing at its start and end; LVM, ZFS and RAID
 * signatures and unknown data warn. s is disk_scan()'s of the same disk; buf: GUARD_BUF bytes. Sectors of 512
 * bytes, else the answer of guard_erase_lock(). */
enum erase_lock guard_erase_check(const struct gpt_io *io, const struct disk_scan *s, void *buf);
/* ---- the disk that must be kept (docs/system/disks-design.md 6.3) ---- */
struct guard_disk_id {
    bool system;                        /* its driver marked it: the system runs from it */
    bool has_guid;                      /* it has a readable GPT */
    uint8_t guid[16];                   /* its GPT disk GUID */
};

/* The index of the system disk among all n listed disks, or -1: it is not certain, and no internal disk may be
 * erased. Certain means exactly one disk is marked and, when the boot loader named a disk (boot_guid, else
 * NULL), exactly one disk carries that GUID and it is the marked one. */
int guard_system_disk(const struct guard_disk_id *d, unsigned n, const uint8_t *boot_guid);

/* What set of several disks the disk is a member of, in words, or NULL: erasing one member loses the whole set.
 * s is disk_scan()'s of the same disk; buf: GUARD_BUF bytes. Sectors of 512 bytes. */
const char *guard_set_member(const struct gpt_io *io, const struct disk_scan *s, void *buf);

/* May this machine write the disk at all? The USB write path is not audited: an external disk is written on a
 * virtual machine only, by an erase and by the installer. Internal disks have their own rule (6.2). */
bool guard_write_machine(bool removable, bool virtual_machine);
