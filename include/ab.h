/* A/B system slots, signed update images and the boot state: formats and the checks on them.
 * Architecture independent. Shared by a platform's stage loader (soc/<soc>/boot/) and the kernel
 * (kernel/update.c). See docs/system/updates.md. The platform supplies "ab_port.h" with
 *   AB_IMG_TARGET    text that names the hardware an image is built for (at most 15 characters)
 *   AB_LOAD_ADDR     where its loader places a system image (also the entry point)
 * On-disk structures use fixed-width fields, are naturally aligned (no padding) and little endian;
 * the code assumes a little-endian CPU, as both supported architectures are. The superblock alone
 * is decoded field by field (ab_super_load), because it is the one structure with 64-bit fields.
 *
 * Positions and sizes on the disk are bytes in 64 bits (a data partition may be larger than 4 GB)
 * and always multiples of AB_BLOCK, which holds for media with 512-byte and with 4096-byte sectors.
 * A slot, and with it an update image, stays below 4 GB.
 *
 * Disk layout (all offsets in bytes, block = 4096):
 *   0x000000  superblock          magic, partition offsets, CRC. Written once by tools/c3update.py disk.
 *   0x001000  boot state, copy 0  \ two copies with CRC and sequence number; a save always
 *   0x002000  boot state, copy 1  / overwrites the older copy, so one valid copy always exists
 *   slot A, slot B                one update image each: 4096-byte signed header + payload
 *   data                          littlefs, the only partition mounted read/write
 * Everything is little endian. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "ab_port.h"

#define AB_BLOCK            4096u
#define AB_SUPER_OFF        0x0000u
#define AB_STATE_OFF(copy)  (0x1000u + 0x1000u * (copy))
#define AB_META_SIZE        0x100000u       /* superblock + boot state live in the first 1 MB */

#define AB_SLOT_A   0
#define AB_SLOT_B   1
#define AB_NONE     0xFF
#define AB_TRIES    3                       /* boots a pending slot gets before it is given up */

/* ---- superblock ----
 * Format 2. On disk: the 64 bytes below, little endian, in this order and without padding.
 * Format 1 (magic "C3OSDISK", 32-bit offsets) was never released; a disk that has it is refused
 * with AB_E_OLDFORMAT and must be rebuilt, it is never converted or overwritten. */
#define AB_SUPER_MAGIC     "C3OSDSK2"
#define AB_SUPER_MAGIC_V1  "C3OSDISK"
#define AB_SUPER_FORMAT    2u
#define AB_SUPER_DISK_SIZE 64u
#define AB_SLOT_SIZE_MAX   0xFFFFF000u      /* a slot is addressed with 32-bit offsets inside it */
struct ab_super {
    char     magic[8];
    uint32_t format;                        /* AB_SUPER_FORMAT */
    uint32_t block;                         /* AB_BLOCK: the unit every value below is a multiple of */
    uint64_t slot_off[2];                   /* bytes from the start of the disk */
    uint64_t slot_size;                     /* bytes per slot, header included; at most AB_SLOT_SIZE_MAX */
    uint64_t data_off, data_size;           /* the data partition, bytes */
    uint32_t flags;                         /* 0 */
    uint32_t crc;                           /* CRC-32 of the 60 bytes before this field */
};
_Static_assert(sizeof(struct ab_super) == AB_SUPER_DISK_SIZE, "struct ab_super must match its 64-byte disk layout");
_Static_assert(offsetof(struct ab_super, crc) == AB_SUPER_DISK_SIZE - 4, "the superblock CRC is its last field");

/* Does the first sector of a disk announce an A/B disk (of either format)? The one test by which the stage
 * loader and the kernel tell the system disk from others. */
static inline bool ab_super_present(const uint8_t *sector)
{
    return !__builtin_memcmp(sector, AB_SUPER_MAGIC, 8) || !__builtin_memcmp(sector, AB_SUPER_MAGIC_V1, 8);
}

/* ---- boot state ---- */
#define AB_STATE_MAGIC 0x53424333u          /* "C3BS" */
enum { AB_SLOT_EMPTY, AB_SLOT_WRITING, AB_SLOT_PENDING, AB_SLOT_GOOD, AB_SLOT_BAD };
enum {                                      /* last_result: what the loader last had to do */
    AB_RES_OK,
    AB_RES_ROLLBACK_NO_CONFIRM,             /* pending slot used up its tries without being confirmed */
    AB_RES_ROLLBACK_VERIFY,                 /* pending slot failed hash or signature at boot */
    AB_RES_FALLBACK_ACTIVE_BAD,             /* the active slot failed to verify; the other one was booted */
    AB_RES_STATE_REBUILT,                   /* both state copies were unreadable; rebuilt from the slots */
    AB_RES_STATE_UNSAVED,                   /* the state could not be saved: no trial was started */
};
struct ab_state {
    uint32_t magic;
    uint32_t seq;                           /* the copy with the higher valid seq wins */
    uint8_t  active;                        /* slot booted by default */
    uint8_t  pending;                       /* slot on trial, or AB_NONE */
    uint8_t  tries;                         /* boots left for the pending slot */
    uint8_t  last_good;                     /* slot that was last confirmed healthy */
    uint8_t  slot_status[2];                /* AB_SLOT_* */
    uint8_t  last_result;                   /* AB_RES_* */
    uint8_t  failed_slot;                   /* slot the last rollback left, or AB_NONE */
    uint32_t slot_version[2];
    uint32_t boot_count;
    uint32_t crc;                           /* CRC-32 of everything before this field */
};

/* ---- update image ---- */
#define AB_IMG_MAGIC   "C3OSUPD1"
#define AB_IMG_HDR     4096u                /* the payload starts here, block aligned */
#define AB_SIG_PURPOSE "c3os-system"        /* signed message: purpose, 0, SHA-256 (tools/c3sign.py) */
struct ab_image {
    char     magic[8];
    uint32_t format;                        /* 1 */
    uint32_t header_size;                   /* AB_IMG_HDR */
    uint32_t version;                       /* major << 20 | minor << 10 | patch; older ones are refused */
    uint32_t flags;                         /* 0 */
    uint32_t payload_size;                  /* bytes of system image after the header */
    uint32_t load_addr;                     /* where the loader copies the payload (AB_LOAD_ADDR) */
    uint32_t entry;
    char     target[16];                    /* AB_IMG_TARGET: refuses images for other hardware */
    char     name[32];                      /* human readable version, e.g. "meoos-0.1.0" */
    uint8_t  payload_sha256[32];
    uint8_t  key_id[8];                     /* first 8 bytes of SHA-256(public key): diagnostics only */
    uint8_t  signature[64];                 /* Ed25519 over purpose, 0, SHA-256(all header bytes before this field) */
};
#define AB_IMG_SIGNED_LEN offsetof(struct ab_image, signature)

/* ---- what the loader tells the kernel. How it gets there is the platform's business
 * (struct update_port in update.h); on QEMU virt it is a fixed RAM address. ---- */
#define AB_HANDOFF_MAGIC 0x4f484333u        /* "C3HO" */
struct ab_handoff {
    uint32_t magic;
    uint8_t  slot;                          /* slot the running system was loaded from */
    uint8_t  trial;                         /* 1: pending slot, must be confirmed */
    uint8_t  result;                        /* AB_RES_* of this boot */
    uint8_t  failed_slot;
    uint32_t version;
    char     name[32];
    uint32_t crc;
};

/* ---- shared code (ab.c) ---- */
struct ab_io {                              /* raw disk access, absolute byte addresses */
    int (*read)(uint64_t addr, void *buf, uint32_t len);
    int (*write)(uint64_t addr, const void *buf, uint32_t len);
    /* Returns when the writes made so far are on stable storage. NULL: every write is durable when
     * write() returns. ab_state_save() calls it, so a saved boot state is always a durable one. */
    int (*sync)(void);
    /* Where the boot state lies, added to AB_STATE_OFF(): 0 on a disk with a superblock; on a partitioned disk
     * the first byte of its boot-state partition. */
    uint64_t state_base;
};

enum {                                      /* errors of the functions below (negative) */
    AB_E_IO = -1, AB_E_MAGIC = -2, AB_E_FORMAT = -3, AB_E_TARGET = -4, AB_E_SIZE = -5,
    AB_E_SIGNATURE = -6, AB_E_HASH = -7, AB_E_NOSTATE = -8,
    AB_E_OLDFORMAT = -9,                    /* a format 1 superblock: the disk must be rebuilt */
};
const char *ab_strerror(int err);
const char *ab_result_name(int res);
const char *ab_status_name(int status);

uint32_t ab_crc32(const void *data, size_t n);
/* A version number as text: "major.minor.patch", or the plain number below 1024, which systems built before
 * X.Y.Z were numbered with. Writes to out and returns it. See docs/system/updates.md, "Version numbers". */
#define AB_VERSION_TEXT 16
const char *ab_version_text(uint32_t version, char out[AB_VERSION_TEXT]);

/* The build number in an image name, "meoos-0.1.0+202701010735": the digits after the last '+'.
 * 0 when there are none, as in images built before build numbers. */
uint64_t ab_build_number(const char *name);

/* Which of two images is newer: by version, and for one version by build number. <0, 0 or >0.
 * Both names are NUL terminated. */
int ab_image_order(uint32_t a, const char *a_name, uint32_t b, const char *b_name);
extern const uint8_t ab_pubkey[32];         /* the key baked into this build (generated header) */
/* An image is accepted if ab_pubkey or a spare key signed it (AB_SPARE_PUBKEYS in the generated header, none
 * unless a build sets them): room to change keys on installed disks, whose loader is never rewritten. */
extern const bool ab_pubkey_is_test;

/* Reads and checks the superblock: every field, that nothing overlaps and that no sum overflows.
 * AB_E_MAGIC: the disk has no MeoOS superblock (a plain disk). AB_E_OLDFORMAT: it has a format 1
 * superblock. AB_E_FORMAT: a format 2 superblock that is damaged or does not make sense. The last
 * two are disks of ours that must not be used, and in particular not be formatted. Writes nothing. */
int  ab_super_load(const struct ab_io *io, struct ab_super *sb);
/* Loads the newest valid copy. *copy gets its index. AB_E_NOSTATE if neither copy is valid. */
int  ab_state_load(const struct ab_io *io, struct ab_state *st, int *copy);
/* seq+1, new CRC, written over the older copy, made durable (io->sync) and read back. One valid
 * copy exists at every moment. */
int  ab_state_save(const struct ab_io *io, struct ab_state *st);
void ab_state_init(struct ab_state *st);

/* Header checks that need no payload: magic, format, target, sizes against the slot, signature. */
int  ab_image_check_header(const struct ab_image *h, uint64_t slot_size);
/* Reads the header of a slot and checks it; then hashes the payload from disk (buf: scratch, at
 * least AB_BLOCK, a multiple of 512). With load != NULL the payload is read to that address and
 * hashed there. */
int  ab_slot_verify(const struct ab_io *io, const struct ab_super *sb, int slot, struct ab_image *h,
                    void *buf, uint32_t buflen, void *load);

/* ---- write guard: the one place that decides whether a block driver may write a range ----
 * Every block driver that can hold the system disk keeps one struct ab_guard for it (all zero =
 * nothing is protected yet) and asks ab_write_allowed() before every write and erase; it must not
 * carry a copy of the rules. The kernel's update code sets the guard up at boot, through the
 * platform's struct update_port (update.h):
 *   [0, sys_end)   the system area. The ordinary block device (the filesystem) never writes there.
 *   ro[]           ranges that nobody writes until the next boot: the superblock and the running
 *                  slot. Ranges can be added, never removed.
 * What is left of the system area (boot state, inactive slot) is open only to the updater's own
 * path into the driver (sys = true), and that path cannot write outside the system area.
 * Addresses are bytes from the start of the disk, in 64 bits. A range that touches a closed area
 * only in part is refused as a whole, and so is one whose end wraps around. */
#define AB_GUARD_RO_MAX 4
struct ab_guard {
    uint64_t sys_end;
    struct { uint64_t start, end; } ro[AB_GUARD_RO_MAX];
    int      nro;
    uint32_t refused;                       /* writes refused so far */
};
void ab_guard_protect_system(struct ab_guard *g, uint64_t end);
void ab_guard_lock_readonly(struct ab_guard *g, uint64_t start, uint64_t end);
/* May [addr, addr + len) be written? sys: the call comes through the updater's path. A refusal is
 * counted in g->refused; reporting it is left to the driver. */
bool ab_write_allowed(struct ab_guard *g, uint64_t addr, uint32_t len, bool sys);
