/* System updates: A/B slots, signed images, automatic rollback. The logic is in kernel/update.c and
 * lib/ab.c and does not depend on the architecture; see docs/system/updates.md.
 *
 * Two kinds of disk have slots: one with an A/B superblock (ab.h), inside which the data partition lies, and one
 * whose slots and boot state are partitions of their own (port.layout: an installed PC disk).
 *
 * A platform with system slots provides:
 *   - "ab_port.h" (constants, see ab.h) and a stage loader that picks, verifies and starts a slot
 *   - the struct update_port below
 *   - a call to update_rootdev() from platform_rootdev(), so that the filesystem gets the data partition */
#pragma once
#include "kernel.h"
#include "ab.h"

struct update_port {
    /* Optional. True if the system disk keeps its slots in partitions of their own: sb gets slot_off, slot_size
     * and the data partition (data_off, data_size), state_base the start of the boot state. The block device given
     * to update_rootdev() is then the data partition itself and stays the file system's. */
    bool (*layout)(struct ab_super *sb, uint64_t *state_base);
    /* Optional: is the disk still the one layout() described? Asked before anything of its system area is
     * written by the running system. */
    bool (*unchanged)(void);
    /* The whole disk, absolute byte addresses. sys_write is the only way into the system area
     * (everything below the data partition) and must refuse the ranges given to lock_readonly. */
    int  (*read)(uint64_t addr, void *buf, uint32_t len);
    /* Whole sectors only. The write is not flushed: the update code calls sync() of the disk's
     * struct blockdev at the points where the order on stable storage matters. */
    int  (*sys_write)(uint64_t addr, const void *buf, uint32_t len);
    /* [0, end) is the system area: the filesystem's block device must refuse writes there */
    void (*protect_system)(uint64_t end);
    /* [start, end) is read-only for every path until the next boot (superblock, running slot) */
    void (*lock_readonly)(uint64_t start, uint64_t end);
    uint32_t (*refused_writes)(void);
    /* What the stage loader left, or NULL / an invalid record if the kernel was started without it */
    const struct ab_handoff *(*handoff)(void);
    /* Optional: an extra condition before a trial slot is confirmed. It must rest on records that
     * only the system's own code can make (never on a task or service name), and *instance must
     * change when the thing it checked was started anew, so that a crash loop is not "healthy". */
    bool (*healthy)(uint32_t *instance);
    int  (*fetch)(const char *name, const char *path);  /* optional: copy a file offered by the host to the filesystem */
};
extern const struct update_port update_port;

/* Called by the platform with its disk. Returns the block device for the filesystem: the data
 * partition of an A/B disk, or the disk itself if it has no A/B superblock. NULL if the disk has a
 * superblock that cannot be used (format 1, damaged, larger than the disk): such a disk is ours,
 * must not be formatted, and the system then runs without storage. */
const struct blockdev *update_rootdev(const struct blockdev *disk);
/* For a platform that found no disk to give to update_rootdev(): a system on trial must still end its trial. */
void update_no_rootdev(void);
/* Did the stage loader start this kernel? May be called before update_rootdev(). */
bool update_loader_booted(void);
/* One line for a status display, e.g. "slot A, version 3 (meoos-3), up to date". Returns its length. */
int update_status_line(char *buf, int max);
/* Mark the running trial slot as good (normally done by the kernel once the system is healthy). 0 or negative. */
int update_confirm(void);

/* ---- interface for apps (the Software Update page of System Settings uses exactly this) ----
 * Plain C calls into the kernel, like the rest of the app API; structures have fixed-width fields. */
enum { UPDATE_IDLE, UPDATE_VERIFYING, UPDATE_WRITING, UPDATE_CHECKING, UPDATE_DONE, UPDATE_FAILED };
enum { UPDATE_LAST_NONE, UPDATE_LAST_INSTALLED, UPDATE_LAST_CONFIRMED, UPDATE_LAST_ROLLED_BACK,
       UPDATE_LAST_REJECTED, UPDATE_LAST_FAILED };

struct update_info {
    uint8_t  supported;         /* 1: the system runs from an A/B slot and can be updated */
    uint8_t  ab_disk;           /* 1: the disk has system slots */
    uint8_t  slot;              /* running slot: 0 = A, 1 = B, 0xFF unknown */
    uint8_t  trial;             /* 1: the running slot is on trial (not confirmed healthy yet) */
    uint8_t  tries;             /* boots left for the pending slot */
    uint8_t  pending;           /* slot on trial (the running one too) or waiting for its trial, or 0xFF */
    uint8_t  test_key;          /* 1: a TEST signing key is baked into this build */
    uint8_t  other_status;      /* AB_SLOT_* of the slot that is not running */
    uint8_t  last_result;       /* UPDATE_LAST_* */
    uint8_t  damaged;           /* 1: a system program in the running slot does not match its checksum */
    uint8_t  reserved[2];
    uint32_t version;           /* running system version */
    uint32_t other_version;     /* version in the other slot, 0 if it holds no usable system */
    uint32_t last_version;      /* version the last result is about, 0 if unknown */
    char     name[32];          /* running system's readable version */
    char     last_text[160];    /* the last result as a sentence */
    char     other_name[32];    /* readable version in the other slot, "" if it holds no usable system */
};
struct update_progress {
    uint8_t  state;             /* UPDATE_* */
    uint8_t  percent;           /* 0-100 over the whole installation */
    uint8_t  reserved[2];
    char     text[96];          /* current step, or the error when state is UPDATE_FAILED */
};

/* Neither this nor update_get_progress() waits for a running installation: both copy a snapshot. */
int  update_get_info(struct update_info *out);          /* always 0 */
/* Verify the image file and install it into the inactive slot, in a kernel task of its own. Returns at
 * once: 0 started, VE_EXIST an installation is already running, VE_NOMEM no task, VE_ACCES not allowed.
 * A process must first have an administrator approve the image: session_admin_request() with the action
 * SESSION_ADMIN_UPDATE_INSTALL and the target "sha256:" + the SHA-256, in lowercase hex, of the image's
 * header block (its first AB_IMG_HDR = 4096 bytes), then this call from the same process. The consent is
 * used up here. A kernel task must be root instead.
 * Follow it with update_get_progress(); the outcome is also in update_info.last_text and survives a
 * restart (/var/update.last, see docs/system/updates.md). */
int  update_apply_start(const char *path);
void update_get_progress(struct update_progress *out);
/* Flush the log and restart the system (into the pending slot if there is one); needs no consent. */
/* The open apps and the person are asked first (system_shutdown_request()): on the desktop it returns 0 at
 * once, and the person may cancel. */
int  update_restart(void);
