/* The Trash, kernel side: move one item into the trash of its volume (fs/trash.c). The layout on disk and
 * the order of the steps are in docs/system/trash.md; the names and the info file text come from trashinfo.h. */
#pragma once
#include "kernel.h"

/* Both act for the calling task (its user and its rights) and return 0 or a negative errno value:
 *   VE_NOENT   no such item
 *   VE_ACCES   an item that is never trashed, or the task may not remove it from its directory
 *   VE_ROFS    the volume is read-only, or its trash folder cannot be created or used
 *   VE_NOSPC   the volume is full
 *   VE_EXIST   no free name is left in the trash; VE_NAMETOOLONG: the path does not fit an info file
 * On any failure the item is where it was and nothing of it is in the trash. */
int trash_put(char *abs);               /* abs: resolved by vfs_resolve(); changed and restored during the call */
int vfs_trash(const char *path);        /* the same for a path as the caller wrote it; apps call this name */
