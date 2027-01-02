/* Make a whole disk into a MeoOS disk (lib/installwrite.c, docs/system/installer-design.md, "The layout written"):
 * partition table, the system partition with the loader, the boot state, two system slots, a swap area where
 * the disk and the machine allow one and the data volume. Whoever calls it has decided that this disk may be
 * erased. No heap and no kernel services, so it is tested on the build host. */
#pragma once
#include "espfs.h"

#define INSTALL_ALIGN        2048u                  /* sectors of 512 bytes: every partition starts on 1 MiB */
#define INSTALL_ESP_SECTORS  131072u                /* 64 MiB */
#define INSTALL_STATE_SECTORS 2048u                 /* 1 MiB: two copies of struct ab_state, include/ab.h */
#define INSTALL_SLOT_LARGE   2097152u               /* 1 GiB per slot on a disk of 32 GB and more */
#define INSTALL_SLOT_SMALL   524288u                /* 256 MiB below that */
#define INSTALL_DATA_MIN     8388608u               /* 4 GiB */
#define INSTALL_WORK         (64u << 10)            /* bytes of work memory */

/* Partition types, as they lie on the disk; the data partition's is that of the boot stick's */
extern const uint8_t install_type_esp[16], install_type_state[16], install_type_slot[16], install_type_swap[16],
                     install_type_data[16];
#define INSTALL_NAME_SLOT_A  "MeoOS system A"
#define INSTALL_NAME_SLOT_B  "MeoOS system B"

struct install_range { uint64_t first, sectors; };  /* sectors 0: not there */
struct install_layout { struct install_range esp, state, slot[2], swap, data; };

/* Where the partitions go on a disk of 'sectors' sectors of 512 bytes. ram_bytes: of the machine, for the swap
 * area; usb: the disk is on USB and gets none. 0, or -ENOSPC (-28): the disk is too small. */
int install_plan(uint64_t sectors, uint64_t ram_bytes, bool usb, struct install_layout *out);
/* The smallest disk install_plan() takes, in sectors */
uint64_t install_min_sectors(void);

enum install_step { INSTALL_CLEAR, INSTALL_TABLE, INSTALL_BOOT, INSTALL_IMAGE, INSTALL_DATA, INSTALL_CHECK };

struct install_guids { uint8_t disk[16], esp[16], state[16], slot_a[16], slot_b[16], swap[16], data[16]; };

struct install_source {
    struct espfs_file loader;                       /* path is ignored: it becomes EFI/BOOT/BOOTX64.EFI */
    struct espfs_file image;                        /* the signed update image for slot A (include/ab.h) */
    uint32_t version;                               /* of that image, for the boot state */
    struct install_guids guid;                      /* random, all different */
    uint32_t serial;                                /* of the system partition */
    uint64_t ram_bytes;
    bool usb;
    /* Make the data volume in sectors [first, first + sectors); 0 or a negative error */
    int (*format)(void *ctx, uint64_t first, uint64_t sectors);
    /* Before each step; an error stops the installation. NULL: nobody watches. */
    int (*step)(void *ctx, enum install_step step);
    void *ctx;
};

/* table and work (INSTALL_WORK bytes) are work memory. 0, -EINVAL (-22: sectors are not 512 bytes), -ENOSPC
 * (-28: the disk, the slot or the system partition is too small), -EIO (-5: what was written does not read
 * back), what step() said, or the drive's error. From the first write on, a failure or a power cut leaves a disk
 * that does not start a system with the data an earlier installation left on it. */
int install_write(const struct gpt_io *io, const struct install_source *src, struct gpt_table *table, void *work);

/* A reinstallation that keeps the person's files: the system partition, the boot state and slot A of a disk that
 * already has the layout are written anew. The partition table, the swap area and the data volume are not written.
 * layout: what install_can_keep() found. As install_write() for the rest; src->guid and src->format are not used.
 * The boot state is cleared first, so that a run that was cut off does not start half a system and can be run
 * again. */
int install_rewrite(const struct gpt_io *io, const struct install_source *src, const struct install_layout *layout,
                    void *work);
