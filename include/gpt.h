/* GPT partition tables: read, check and write them (lib/gpt.c, docs/system/disks-design.md).
 * No heap and no kernel services: the drive is the callbacks of struct gpt_io and all memory is the caller's,
 * so the same code is tested on the build host (tests/host/gpt_test.c). Nothing here locks: one caller at a time
 * per drive.
 *
 * Partition tables come from drives that others wrote. Every field is checked before it is used. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define GPT_MAX_PARTS     32            /* partitions kept in memory; a table with more is GPT_UNSUPPORTED */
#define GPT_ENTRIES       128           /* entries of a table gpt_write() makes */
#define GPT_NAME_CHARS    36            /* UTF-16 units of a partition name */
#define GPT_SECTOR_MAX    4096u         /* sector sizes are 512, 1024, 2048 or 4096 bytes */
#define GPT_ALIGN_BYTES   (1u << 20)    /* partitions that gpt_span() proposes start and end on this */

/* A drive. read and write move whole sectors and return 0 or a negative error, which the functions below pass
 * on; sync returns when what was written is on stable storage. write and sync may be NULL for gpt_read(). */
struct gpt_io {
    int (*read)(void *ctx, uint64_t lba, void *buf, uint32_t count);
    int (*write)(void *ctx, uint64_t lba, const void *buf, uint32_t count);
    int (*sync)(void *ctx);
    void *ctx;
    uint32_t sector_size;               /* bytes */
    uint64_t sectors;                   /* size of the drive */
};

/* GUIDs are the 16 bytes as they are on the disk (the first three groups of the text form are little endian) */
struct gpt_part {
    uint8_t  type[16], guid[16];
    uint64_t first, last;               /* sectors, both inside the partition */
    uint64_t attrs;
    uint32_t slot;                      /* entry in the table, from 0: partition number minus one */
    uint16_t name[GPT_NAME_CHARS];      /* UTF-16, zero filled after the end */
};

struct gpt_table {
    uint8_t  disk_guid[16];
    uint64_t first_usable, last_usable; /* sectors partitions may occupy */
    uint32_t flags;                     /* GPT_F_* */
    unsigned nparts;
    struct gpt_part part[GPT_MAX_PARTS];    /* in table order */
};

/* Flags of a table that was read: the table is good, but something around it is not */
#define GPT_F_PRIMARY_BAD  1u           /* taken from the backup copy */
#define GPT_F_BACKUP_BAD   2u
#define GPT_F_MISMATCH     4u           /* both copies are good and differ; the primary was taken */
#define GPT_F_HYBRID       8u           /* the MBR lists real partitions besides the protective entry */
#define GPT_F_NO_PMBR     16u           /* the protective MBR is missing */

/* What gpt_read() found. None of these means "blank": a file system may cover a drive without any table. */
enum {
    GPT_OK = 0,                 /* *table is filled */
    GPT_NONE = 1,               /* no MBR signature and no GPT */
    GPT_MBR = 2,                /* a boot signature and no protective entry: an MBR table, or a FAT or NTFS boot sector */
    GPT_DAMAGED = 3,            /* there was a GPT here and no copy of it is good */
    GPT_UNSUPPORTED = 4,        /* a newer revision, a larger entry array or more partitions than fit */
};
enum { GPT_E_INVAL = -22, GPT_E_NOSPC = -28 };

/* buf: io->sector_size bytes of work memory. Returns one of GPT_OK..GPT_UNSUPPORTED, or a negative error: a
 * sector that was needed to decide could not be read. A drive that cannot be read is never GPT_NONE. */
int gpt_read(const struct gpt_io *io, struct gpt_table *table, void *buf);

/* Write both copies and the protective MBR. The table is checked first: on GPT_E_INVAL nothing was written.
 * A write is cut short by a power failure: a drive that had a good table then still reads as the old or the new
 * one. A drive that had none may read as GPT_DAMAGED. buf: as for gpt_read(). Returns 0 or a negative error. */
int gpt_write(const struct gpt_io *io, const struct gpt_table *table, void *buf);

/* Zero the first and the last GPT_ALIGN_BYTES (the whole of a smaller drive), so that no earlier table or file
 * system is found there again, and sync. buf: buf_sectors sectors of work memory. Returns 0 or a negative error. */
int gpt_clear(const struct gpt_io *io, void *buf, uint32_t buf_sectors);

/* An empty table for this drive. GPT_E_NOSPC if the drive is too small to hold one. The caller supplies the
 * random GUID. */
int gpt_new(const struct gpt_io *io, struct gpt_table *table, const uint8_t disk_guid[16]);
/* The usable area cut to GPT_ALIGN_BYTES boundaries: where a single partition over the whole drive goes.
 * GPT_E_NOSPC if nothing is left. */
int gpt_span(const struct gpt_io *io, const struct gpt_table *table, uint64_t *first, uint64_t *last);
/* Add a partition in the lowest free slot. name is UTF-8 and is cut after GPT_NAME_CHARS units at a character;
 * GPT_E_INVAL for bytes that are not UTF-8, a zero type, or sectors outside the usable area or in use;
 * GPT_E_NOSPC when the table is full. */
int gpt_add(struct gpt_table *table, const uint8_t type[16], const uint8_t guid[16], uint64_t first, uint64_t last,
            const char *name);
/* The name as UTF-8, cut at a character to fit; always terminated when size > 0. */
void gpt_name(const struct gpt_part *part, char *out, size_t size);

/* The type of a partition that holds a SenFS volume: 44b6b2ad-248e-46b3-a85b-3a7e77decae0 */
extern const uint8_t gpt_type_senfs[16];
