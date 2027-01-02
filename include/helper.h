/* helper.h - names and paths of the helper programs of installed apps (docs/packages/helpers.md). No kernel types here: the
 * functions (proc/helper.c) are also built and tested on the host (tests/host/helper_test.c). */
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define HELPER_ROOT "/data/apps/"      /* <root><id>/app.elf, <root><id>/libexec/<name> */
#define HELPER_DIR  "libexec"
#define HELPER_NAME_MAX 32             /* including the NUL; app ids ([a-z0-9-], no leading '-') have the same limit */

/* A helper's name: letters, digits, '-' and '_', 1 to 31 characters, the first a letter or a digit; no dot */
bool helper_name_ok(const char *name);
/* The program of helper `name` of app `id`; false: a name is not allowed or it does not fit */
bool helper_path(const char *id, const char *name, char *out, size_t max);
/* Is this normalized absolute path a helper of an app? Gives the app's id (HELPER_NAME_MAX bytes) */
bool helper_path_id(const char *path, char *id);
/* Is this normalized absolute path a file of the package of app `id`, under <root><id>/? What a process without the
 * files right may still read. */
bool helper_own_file(const char *id, const char *path);
/* Is `exe`, the program of a process whose app id is `id`, the program of that installed app (app.elf or a helper)? */
bool helper_caller_ok(const char *exe, const char *id);
