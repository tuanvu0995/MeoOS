/* What the installer puts into the new data volume before the system's first start (lib/installfiles.c,
 * docs/system/installer-design.md, "What the new data volume holds"). No kernel services: tested on the build host. */
#pragma once
#include "senfs.h"

/* On a volume just made. Always /var/upd, where update images are put. keys: the lines of the owner's
 * authorized_keys, or "" (a build without SSH_KEY); only with a key is there /root/.ssh/authorized_keys, an SSH
 * server configuration that takes keys alone, and the server switched on. 0 or a SENFS_ERR_* value. */
int install_files(const struct senfs_bdev *dev, const struct senfs_mem *mem, const char *keys, int64_t now);
