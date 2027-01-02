/* The Trash, the part that puts an item in: names, the info file text and the refusal rules, as pure
 * functions over strings (lib/trashinfo.c). No VFS, no tasks, no allocation: the system call that trashes
 * an item is built from these, and they are tested on the host (tools/test-trash.sh). The layout follows
 * the freedesktop.org Trash specification 1.0; see docs/system/trash.md and change both together. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "clock.h"

#define TRASH_HOME_DIR      ".trash"        /* trash of the volume that holds the home directory: <home>/.trash */
#define TRASH_VOLUME_PREFIX ".Trash-"       /* trash of any other volume: <mount point>/.Trash-<uid> */
#define TRASH_FILES_DIR     "files"         /* the items, under their stored names */
#define TRASH_INFO_DIR      "info"          /* one <stored name>.trashinfo per item */
#define TRASH_INFO_SUFFIX   ".trashinfo"
#define TRASH_DIR_MODE      0700            /* permission bits of the three directories */
#define TRASH_NAME_TRIES    999             /* highest attempt number for trash_stored_name() */
#define TRASH_NAME_MIN      8               /* a volume whose paths leave fewer bytes for a stored name has no trash */

/* Every function that fills a buffer returns the length written (without the terminating zero), or -1 when
 * the result does not fit in max bytes or an argument is unusable; out then holds nothing of value. */

/* Percent-encode a path: letters, digits, "-._~" and "/" stay, every other byte becomes %XX. */
int  trash_encode_path(const char *path, char *out, size_t max);

/* The text of an info file. path is what trash_recorded_path() returned; when is local time (pass the
 * date of time 0 while the clock is not set: readers treat such a date as "age unknown"). */
int  trash_info_text(const char *path, const struct datetime *when, char *out, size_t max);

/* The name an item gets in the trash. Attempt 1 is the item's own name, attempt n (2..TRASH_NAME_TRIES) the
 * name with ".n" appended. name_max is the longest stored name in bytes: the caller passes the smaller of
 * (longest file name - strlen(TRASH_INFO_SUFFIX)) and what the path limit leaves under the info directory;
 * a longer name is cut at a UTF-8 character boundary before the suffix is added. */
int  trash_stored_name(const char *name, int attempt, size_t name_max, char *out, size_t max);

/* The trash directory for items on the volume mounted at mount. on_home_volume: the home directory is on
 * that volume. */
int  trash_dir(const char *mount, const char *home, bool on_home_volume, unsigned uid, char *out, size_t max);

/* The path to record for an item: the absolute path in the home trash, the path relative to the mount
 * point in a volume's trash. Returns a pointer into abs. */
const char *trash_recorded_path(const char *abs, const char *mount, bool on_home_volume);

/* True when abs must not be trashed: "/", the mount point, the home directory or a directory that holds
 * it, and any path with a component named ".trash" or starting with ".Trash-" (a trash directory of any
 * user on any volume, or anything inside one), or below ".Trash" at the top of the volume. abs, mount and
 * home are absolute, normalized paths, and mount is the mount point of the volume abs is on. */
bool trash_refused(const char *abs, const char *mount, const char *home);
