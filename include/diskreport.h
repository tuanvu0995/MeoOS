/* What the person is told before a disk is erased (lib/diskreport.c, docs/system/disks-design.md 6.4): what is on it,
 * and what follows. The installer's confirmation shows the rows and the warning lines, the question at the machine
 * the warning lines. No heap and no kernel services: tests/host/diskreport_test.c. Only reads. */
#pragma once
#include "diskguard.h"

#define REPORT_ROWS  12
#define REPORT_WIDTH 64                 /* bytes of a warning line with its 0 */
#define REPORT_LINE_CHARS 52            /* what the question at the machine has room for */

/* What was found, REPORT_* bits */
#define REPORT_SYSTEM       1u          /* an operating system */
#define REPORT_UNREADABLE   2u          /* encrypted, locked or not readable: nothing says what is lost */
#define REPORT_SET          4u          /* a member of a RAID set or a pool */
#define REPORT_BOOT         8u          /* something a firmware may start from */
#define REPORT_OTHER_BOOT  16u          /* its boot partition may start a system on another disk */
#define REPORT_KEEP        32u          /* it can be reinstalled with its files kept (set by the kernel) */

/* The icon of a row */
enum { REPORT_ICON_SYSTEM, REPORT_ICON_VOLUME, REPORT_ICON_LOCK, REPORT_ICON_UNKNOWN };

struct report_row {
    uint8_t icon;                       /* REPORT_ICON_* */
    char label[35];
    char size[12];                      /* "412G used", or the size of the partition */
};

struct disk_report {
    uint32_t flags;                     /* REPORT_* */
    uint32_t nrows;                     /* the systems, then the volumes by label, then the boot files */
    /* What is lost here (a set, systems, files), then a system elsewhere that may stop starting. An empty line
     * ends them: both are empty only for a disk with nothing of the person's on it. */
    char warn[2][REPORT_WIDTH];
    struct report_row row[REPORT_ROWS];
};

struct report_disk {
    struct gpt_io io;
    const char *name;                   /* how the person knows the disk */
};

struct report_work {
    struct disk_scan scan;
    struct gpt_table table;
    uint8_t buf[GUARD_BUF];
};

/* disks: the chosen one (target) and every other disk the system does not run from. locked: the drive's own
 * lock keeps it from being read. */
void disk_report(const struct report_disk *disks, unsigned n, unsigned target, bool locked, struct report_work *w,
                 struct disk_report *out);

/* A size as the system writes it, "96M" or "1.5G": one decimal only under 10, cut off, not rounded */
const char *report_size(uint64_t bytes, char out[16]);
