/* The system slots of an installed disk, found in its partition table (slotload.c, docs/system/installer-design.md, "How
 * the installed disk starts"). Used by the UEFI stage, which starts a slot, and by the kernel, which updates the
 * other one. The disk is the read callback, so this is tested on the build host (tests/host/installwrite_test.c).
 * What lies in a slot is checked by lib/ab.c, and which slot starts is chosen by lib/abboot.c. */
#pragma once
#include <stdbool.h>
#include "ab.h"

struct slot_disk {
    /* len bytes, a multiple of block_size, from block lba into buf; false: they cannot be read */
    bool (*read)(void *ctx, uint64_t lba, void *buf, uint32_t len);
    void *ctx;
    uint32_t block_size;                /* 512 to 4096 */
    uint64_t blocks;
};

struct slot_layout {                    /* bytes from the start of the disk */
    uint8_t  disk_guid[16];
    uint64_t state_off, state_size;     /* the boot-state partition */
    uint64_t slot_off[2], slot_size;    /* slot_size: of the smaller of the two */
};

enum slot_result {
    SLOT_OK,
    SLOT_NONE,                          /* no GPT, or not all three partitions: a disk without system slots */
    SLOT_UNREADABLE,
};

/* Find the boot state and slots A and B by partition type and name. These are the ranges that get written, so a
 * table in which one of the three leaves the usable area or shares a sector with any other partition is refused.
 * work: 4096 bytes. */
enum slot_result slot_find(const struct slot_disk *d, struct slot_layout *out, void *work);

/* The offset of the UEFI entry point of an image of 'size' bytes (its PE header, start.S), or 0 */
uint32_t slot_entry(const uint8_t *image, uint32_t size);
