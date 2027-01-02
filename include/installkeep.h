/* May a disk be reinstalled with its files kept (lib/installkeep.c, docs/system/installer-design.md, "Keeping the
 * files")? Only reads. No kernel services: tests/host/installkeep_test.c. */
#pragma once
#include "diskscan.h"
#include "installwrite.h"
#include "senfs.h"

struct install_keep_work {
    struct gpt_table table;
    struct disk_scan scan;
    uint8_t buf[INSTALL_WORK];
};

/* True: the disk has the installer's layout and nothing else: by partition type and name, the system partition
 * holds only MeoOS's loader (or nothing, after a run that was cut off), and the data partition holds a SenFS
 * volume that mounts read-only. image_size: of the image that would go into a slot. *out: where the parts are. */
bool install_can_keep(const struct gpt_io *io, uint64_t image_size, const struct senfs_mem *mem,
                      struct install_keep_work *w, struct install_layout *out);
