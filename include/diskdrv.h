/* The NVMe and SATA drivers (drivers/storage/, docs/drivers/internal-disks.md) and what the platform calls. Read only:
 * they register their disks with a read function and no write (include/disks.h). */
#pragma once

/* The NVMe and SATA write and flush commands are compiled for either policy that writes an internal disk
 * (docs/system/disks-design.md 6.2, 6.3). Which disk may be written is decided by kernel/disks.c, per flag. */
#if defined(DISK_INTERNAL_GRANT) || defined(DISK_INTERNAL_ERASE) || defined(DISK_INTERNAL_ROOT)
#define DISK_WRITE_PATH 1
#endif
#include "disks.h"

#define DISK_IO_BYTES 4096u             /* most bytes a driver moves in one command */

/* Find the disks of one kind and register them; once, at boot */
void nvme_probe(void);
void ahci_probe(void);
/* Say in the kernel log what every listed disk holds (drivers/storage/report.c) */
void disks_report_log(void);
