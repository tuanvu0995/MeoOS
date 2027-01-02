/* The disks of the machine and the guard on writing them (kernel/disks.c, docs/system/disks-design.md).
 *
 * Every disk driver registers its whole disks here, and everybody else reaches a disk only through this list.
 * Every disk is read-only. Only one kernel job at a time writes one disk, inside sector ranges it declared; no
 * process ever holds write access. The list alone keeps the write function of a driver. The disk the system runs from is never granted: the file system and the updater keep
 * their own view of it (platform_rootdev(), include/ab.h). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "hal.h"
#include "diskscan.h"
#include "diskseen.h"

#define DISKS_MAX       16              /* disks listed at once */
enum disk_bus { DISK_VIRTIO, DISK_USB, DISK_NVME, DISK_SATA };

/* ---- for the drivers ---- */

#define DISK_F_REMOVABLE    1u          /* an external disk: it can be unplugged */
#define DISK_F_SYSTEM       2u          /* the system runs from it */
#define DISK_F_LOG          4u          /* the kernel log is written to it */
#define DISK_F_READONLY     8u          /* the device itself takes no writes */
#define DISK_F_WRITE_CACHE 16u          /* a write may be in a volatile cache until sync() */
#define DISK_F_LOCKED      32u          /* a locked self-encrypting disk */

/* One disk as its driver registers it. read, write and sync move whole sectors inside the disk, any count,
 * and return 0 or a BLK_E* error. The list calls them with its lock for that disk held, one at a time.
 * write is NULL for a driver that cannot write; such a disk is never granted. NVMe and SATA set write only in a
 * build with DISK_INTERNAL_GRANT=1 or DISK_INTERNAL_ERASE=1, so that otherwise the kernel holds no command that changes them; with it they
 * have write and flush (sync) and no other command that changes a disk. */
struct disk {
    enum disk_bus bus;
    uint8_t  pci_bus, pci_dev, pci_fn;  /* its controller, zero without one */
    char     model[DISK_MODEL_MAX];     /* printable ASCII, trimmed (disk_text()), empty if unknown */
    char     serial[DISK_SERIAL_MAX];
    uint32_t nsid;                      /* NVMe: the namespace, else 0 */
    uint8_t  eui64[8], nguid[16];       /* NVMe: its identifiers, zero if it has none */
    uint32_t sector_size;               /* bytes: 512 to 4096; only 512 can be granted */
    uint64_t sectors;
    uint32_t flags;                     /* DISK_F_* */
    int    (*read)(void *ctx, uint64_t lba, void *buf, uint32_t count);
    int    (*write)(void *ctx, uint64_t lba, const void *buf, uint32_t count);
    int    (*sync)(void *ctx);
    /* Ask the drive again what it is (lib/diskseen.c): 0 and *now filled, or an error when it is gone or does not
     * answer. NULL: the driver removes a disk that leaves (disk_remove()), and what it registered stands. */
    int    (*identify)(void *ctx, struct disk_identity *now);
    void    *ctx;
};

/* Copies *d. Returns the id of the disk, never reused until the next boot, or 0: the list is full. */
uint32_t disk_add(const struct disk *d);
/* The driver learnt what the disk is used for: adds DISK_F_* bits. */
void disk_set_flags(uint32_t id, uint32_t flags);
/* The disk left. Its views fail with BLK_ENODEV from now on and its grant ends. */
void disk_remove(uint32_t id);
/* A text field of an identify answer into out (size > len): unprintable bytes become '?', blanks at both ends
 * are dropped. swapped: ATA strings, whose bytes come in swapped pairs. */
void disk_text(char *out, const uint8_t *in, unsigned len, bool swapped);

/* ---- what is there ---- */

/* What was found on a disk, DISK_HAS_* bits. None set does not mean the disk is blank: only a few sectors are
 * read, so a disk on which nothing was recognised is DISK_HAS_UNKNOWN. */
#define DISK_HAS_EFI         1u         /* an EFI system partition */
#define DISK_HAS_WINDOWS     2u         /* NTFS, BitLocker or a partition of Windows */
#define DISK_HAS_LINUX       4u
#define DISK_HAS_OTHER_OS    8u         /* Apple, BSD and others, or a member of a RAID set */
#define DISK_HAS_SENOS      16u         /* this system or one of its volumes */
#define DISK_HAS_DATA       32u         /* a plain data partition or file system: FAT, exFAT */
#define DISK_HAS_UNKNOWN    64u         /* contents or a table that are not understood */
#define DISK_HAS_UNREADABLE 128u        /* a sector needed to decide could not be read */

#define DISK_S_GRANTED  1u              /* a job holds the grant */
#define DISK_S_BUSY     2u              /* an operation is running on it */

struct disk_info {
    uint32_t id;
    uint32_t change;                    /* moves whenever the contents may have changed */
    enum disk_bus bus;
    char     model[DISK_MODEL_MAX], serial[DISK_SERIAL_MAX];
    uint32_t sector_size;
    uint64_t sectors;
    uint32_t flags;                     /* DISK_F_* */
    uint32_t state;                     /* DISK_S_* */
    uint32_t contents;                  /* DISK_HAS_*, as of the last scan; 0: not scanned (no scanner yet) */
    bool     ejected;                   /* disk_set_ejected() */
};

/* The GPT disk GUID the boot loader named (NULL: none), for the platform to call before disks_init(). A disk that
 * carries it is never erased. */
void disks_boot_guid(const uint8_t *guid);
/* Look at what the registered disks hold and log one line each. Once at boot, after the drivers. */
void disks_init(void);
/* The n-th disk from 0, or the disk with this id. 0, or -ENODEV (-19): no such disk. */
int disk_info_at(unsigned n, struct disk_info *out);
int disk_info_get(uint32_t id, struct disk_info *out);
/* Read what the disk holds now (lib/diskscan.c). table: the GPT, when s->table is SCAN_GPT, its entries in the
 * order of s->part. 0, -ENODEV, or -ENOMEM (-12). */
int disk_inspect(uint32_t id, struct disk_scan *s, struct gpt_table *table);
/* Why the Disks app cannot erase the disk (C3_LOCK_*), and what an erase would destroy, also while it is not locked
 * (C3_WARN_*). s: from disk_inspect(). A mounted volume is not part of the answer. Reads the disk. */
void disk_erase_verdict(uint32_t id, const struct disk_scan *s, uint8_t *lock, uint8_t *warning);
/* The whole disk, read-only: its write always fails with BLK_EROFS. NULL: no such disk. The view stays valid
 * memory until the next boot and fails with BLK_ENODEV once the disk has left. */
const struct blockdev *disk_view(uint32_t id);

/* ---- writing one disk (docs/system/disks-design.md 6.2) ----
 * One job, or volumes that are mounted: the two ways anything of a listed disk is written. A disk is never
 * refused for what it holds (include/diskreport.h says what the person is warned of), only when it is the
 * system's or cannot be written correctly. An external disk is written on a virtual machine only, until the
 * USB write path has been audited; an internal one needs the build flag of 6.2 or 6.3. */

enum disk_purpose {
    DISK_ERASE,         /* the Disks app */
    DISK_INSTALL,       /* the installer */
};

/* Why a disk cannot be granted, DISK_NO_* bits; 0: it may be, after the consent and the question. */
#define DISK_NO_DEVICE_WRITE  1u        /* no write function, a read-only or locked device */
#define DISK_NO_IN_USE        2u        /* the system or log disk (or its twin), busy, or the system disk unknown */
#define DISK_NO_MOUNTED       4u        /* a volume of it is mounted */
#define DISK_NO_SECTOR_SIZE   8u        /* not 512 bytes */
#define DISK_NO_TOO_SMALL    16u        /* to install onto (include/installwrite.h) */
#define DISK_NO_MACHINE      32u        /* an external disk of a real machine; installing onto it is allowed */
#define DISK_NO_INTERNAL     64u        /* internal, and this build does not write such disks */
#define DISK_NO_IDENTITY    128u        /* cannot be told from another disk */
uint32_t disk_refusal(uint32_t id, enum disk_purpose purpose);

/* The warnings before the disk is erased; reads every disk. 0, -ENODEV or -ENOMEM. */
struct disk_report;
int disk_report_of(uint32_t id, struct disk_report *out);

/* The consent an administrator gives first (session_admin_request(), include/session.h): the action is
 * "disk-erase", "disk-erase-internal" or "disk-install", the target is written by this call. The dialog also
 * asks for the last four characters of the serial. 0, or -ENODEV. */
#define DISK_TARGET_MAX 32
int disk_consent_target(uint32_t id, char out[DISK_TARGET_MAX]);

struct disk_range { uint64_t first, count; };       /* sectors of the disk */
#define DISK_RANGES_MAX 16

/* The work of a job, run in a kernel task of its own. disk can be written only by that task, only where one
 * declared range holds the whole write, and only until this function returns; after the asking task has exited
 * or the disk has left, writes fail. Returns 0 or a negative errno. */
typedef int (*disk_job_fn)(const struct blockdev *disk, void *arg);

/* Start the one job. Called in the task that holds the consent for the disk (used up by this call). It asks at
 * the machine with confirm_ask() and holds the disk busy until the job ends. Right before the first write the
 * disk's identity and partition table are read again: if they are not what was asked about, nothing is written
 * and the job ends with -ESTALE. change: the value the caller showed to the user. ranges are copied. arg must
 * stay valid until disk_job_state() says done.
 * 0: started; -ENODEV, -ESTALE (-116: the disk changed), -EPERM (-1: disk_refusal()),
 * -EACCES (-13: no consent, or not confirmed at the machine), -EINVAL (a range outside the disk),
 * -EBUSY (-16: another job runs). */
int disk_job_start(uint32_t id, uint32_t change, enum disk_purpose purpose,
                   const struct disk_range *ranges, unsigned nranges, disk_job_fn fn, void *arg);
/* The running or last job: 1 running, 0 done with *result what its function returned, -ENOENT (-2) none yet.
 * what: what it was started for; wrote: whether anything was written. Each may be NULL. */
int disk_job_state(uint32_t *id, int *result, enum disk_purpose *what, bool *wrote);
/* For the job's function, whose disk is checked before every write (lib/diskseen.c): once it has written its
 * partition table and synced, and then at the start of every phase. 0, or -ESTALE (-116). */
int disk_job_table_written(void);
int disk_job_phase(void);
/* A grant is held: kexec asks, and refuses. */
bool disk_grant_held(void);

/* ---- the system of an installed disk (docs/system/installer-design.md) ---- */

/* The data volume of the internal disk whose GPT disk identifier is guid, for platform_rootdev() at boot: the one
 * partition of the MeoOS data type on the one disk that carries that identifier. It can be written only in a build
 * with DISK_INTERNAL_ROOT=1, and only inside that partition. The disk is marked DISK_F_SYSTEM: it is never
 * granted. NULL: no such disk, more than one, or no such partition. Once. */
const struct blockdev *disk_root_open(const uint8_t guid[16]);

/* Is it still the disk that was opened: its table read again, with the same identifier and the same data, boot
 * state and slot partitions? Asked before the updater writes. */
bool disk_root_unchanged(void);

/* The system slots of that disk, for the updater (include/update.h). Byte addresses on the whole disk.
 * disk_root_read() reads anywhere on it. disk_root_sys_write() writes whole sectors, only inside a range given
 * to disk_root_allow() (at most DISK_ROOT_RANGES, each the start of a boot-state or slot partition of the table,
 * so never the system partition, the swap area, the data or a copy of the table) and only with
 * DISK_INTERNAL_ROOT=1. disk_root_data(): the data partition. All are errors without disk_root_open(). */
#define DISK_ROOT_RANGES 3
bool disk_root_data(uint64_t *addr, uint64_t *len);
/* Started from the install stick, live: a kernel that may install (DISK_INTERNAL_GRANT, only the stick's) whose
 * data is not on an internal disk. The session is a guest's then, and administrator questions ask for no password
 * (docs/system/installer-design.md, "Live"). */
bool system_live(void);
uint64_t disk_root_sectors(void);        /* of the whole disk, 512 bytes each */
int  disk_root_read(uint64_t addr, void *buf, uint32_t len);
void disk_root_allow(uint64_t addr, uint64_t len);
int  disk_root_sys_write(uint64_t addr, const void *buf, uint32_t len);

/* A partition of a view: the sectors [first, first + count) of parent, described by *out, which the caller
 * keeps. It can be written only where parent can. 0, or BLK_EINVAL: outside parent. */
struct disk_part {
    struct blockdev dev;
    const struct blockdev *parent;
    uint64_t first;
};
int disk_part_view(const struct blockdev *parent, uint64_t first, uint64_t count, struct disk_part *out);

/* ---- what the consent dialog says (gui/admin.c) ---- */
#define DISK_TAIL_MAX 13
/* The wording of "disk-erase", "disk-erase-internal" and "disk-install" for this target, from the list alone (no
 * disk is read, so it may be called with the display server's lock held). tail: what the administrator has to
 * type, the last characters of the serial or "none". false: no such disk any more, or it changed. */
bool disk_consent_words(const char *action, const char *target, char question[64], char detail[2][52],
                        char tail[DISK_TAIL_MAX]);

/* ---- a mounted volume ----
 * The blocks [first, first + count) of a disk for the file system. It can be written only on a removable disk
 * that may be written at all; an internal disk is mounted read-only. While it is open the disk cannot be granted.
 * The disk the system runs from is never opened. */
struct disk_volume {
    struct blockdev dev;                /* what the file system gets */
    void *entry;                        /* the list's own */
    uint64_t first;
};
/* 0, -ENODEV, -EPERM (-1: the system disk), -EBUSY (-16: a job runs on it), -EINVAL (outside the disk) */
int disk_volume_open(uint32_t id, uint64_t first, uint64_t count, struct disk_volume *out);
void disk_volume_close(struct disk_volume *v);
bool disk_volume_gone(const struct disk_volume *v);         /* the disk left */
/* The person ejected (true) or mounted (false) a volume of the disk. It counts as ejected only if it is external,
 * still there and has no other volume mounted. A change is reported on /volumes (vfs_disk_event()). */
void disk_set_ejected(uint32_t id, bool ejected);
