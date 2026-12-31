/* The name a user gives a new volume. It becomes the partition name, the file system label and the folder the
 * volume is mounted on, so it is checked before the first write of an erase. */
#pragma once
#include <stdbool.h>

#define VOLNAME_MAX 31      /* bytes, without the NUL: what a volume label holds */

/* 1 to VOLNAME_MAX bytes of well-formed UTF-8, without "/" and control characters, and neither "." nor "..". */
bool volume_name_ok(const char *s);
