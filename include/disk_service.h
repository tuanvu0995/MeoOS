/* What the Disks app asks the kernel to do beyond listing: erase an external disk (kernel/disk_erase.c) and mount
 * or eject a volume (kernel/disk_mount.c). Called by proc/sys_disk.c. Results are 0 or a negative errno. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "disk_abi.h"

/* Erase the disk into a GPT with one SenFS volume named label, whose top folder belongs to uid and gid. Called in
 * the task that holds the consent "disk-erase". Returns when the job has started (disk_job_start()). */
/* A new SenFS volume on the whole of part, whose top folder belongs to uid and gid. 0 or a negative error. */
struct blockdev;
int disk_format_volume(const struct blockdev *part, const char *label, uint16_t uid, uint16_t gid);
int disk_install_files(const struct blockdev *part, const char *keys);     /* include/installfiles.h */
struct senfs_mem;
const struct senfs_mem *disk_senfs_mem(void);       /* the library's memory, from the kernel's heap */

/* ---- installing (kernel/disk_install.c, docs/system/installer-design.md) ---- */
struct c3_install;
struct c3_disk_report;
/* Can this disk be installed onto? 0 with *out filled, or -ENODEV (-19). */
int disk_install_check(uint32_t id, struct c3_install *out);
/* What an installation would erase (include/diskreport.h). Reads the disks. 0, -ENODEV or -ENOMEM. */
int disk_install_report(uint32_t id, struct c3_disk_report *out);
/* Start the job; the caller holds the consent "disk-install". As disk_job_start(). */
int disk_install_start(uint32_t id, uint32_t change, bool keep);
/* The running or last installation, as disk_erase_state(). */
int disk_install_state(struct c3_disk_job *out);

int disk_erase_start(uint32_t id, uint32_t change, const char *label, uint16_t uid, uint16_t gid);
int disk_erase_state(struct c3_disk_job *out);              /* -ENOENT (-2): nothing was erased since boot */

int disk_mount(uint32_t id, uint32_t part);
int disk_unmount(uint32_t id, uint32_t part);
/* Where a partition is mounted, into out; false: it is not */
bool disk_mount_path(uint32_t id, uint32_t part, char *out, size_t n);
/* Start the task that lets go of the volumes of a disk that left. Once at boot, before a disk can be mounted. */
void disk_mounts_init(void);
/* A disk left: safe under a driver's locks, it only wakes that task. */
void disk_mounts_left(void);
/* The n-th mounted volume of another disk, from 0; false: there are no more */
bool disk_volume_at(unsigned n, struct c3_volume *out);

/* Check a mounted volume in the background, one at a time (kernel/disk_check.c) */
int disk_check_start(const char *at);                       /* -ENOENT, -EBUSY, -ENOTSUP, -ENOMEM */
int disk_check_state(struct c3_disk_check *out);            /* -ENOENT: nothing was checked since boot */
int disk_check_cancel(void);

/* Whether the calling process is the Disks system app (proc/sys_disk.c): nobody else erases an internal disk */
bool disk_caller_is_disks_app(void);
