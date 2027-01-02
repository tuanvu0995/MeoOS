/* Which of several disks the system runs from, decided by what is on them, never by where they are plugged in:
 * writing to the wrong disk loses data (lib/rootdisk.c, docs/drivers/overview.md). The disk driver asks only when the
 * machine has more than one disk; a single disk is the root whatever it holds. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "hal.h"

#define ROOTDISK_MAX    8               /* disks looked at; more are ignored, with a warning */
#define ROOTDISK_BUF    (64u << 10)     /* bytes of work memory for the functions that read */

enum {
    ROOTDISK_AB,                        /* an A/B system disk (include/ab.h) */
    ROOTDISK_VOLUME,                    /* a file system of this system over the whole disk, damaged or newer included */
    ROOTDISK_BLANK,                     /* never used */
    ROOTDISK_OTHER,                     /* anything else: a partitioned disk, foreign or unknown contents */
    ROOTDISK_UNREADABLE,
};

/* Blank = every byte of the first 2 MB and of the last 64 KB is zero, which covers where file systems, a
 * partition table (also the copy at the end of a GPT disk) and an A/B superblock keep their first structures.
 * 1 = blank, 0 = not, negative = read error. buf: ROOTDISK_BUF bytes. */
int disk_is_blank(const struct blockdev *dev, void *buf);
/* ROOTDISK_*. Reads only. buf: ROOTDISK_BUF bytes. */
int rootdisk_kind(const struct blockdev *dev, void *buf);
/* The index of the root among n disks of these kinds, or -1: none can be told apart safely, use none of them.
 * loader: the stage loader started the kernel, so the root is the A/B disk. */
int rootdisk_pick(const uint8_t *kinds, int n, bool loader);
