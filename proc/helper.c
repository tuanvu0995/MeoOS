/* Names and paths of the helper programs of installed apps (include/helper.h, docs/packages/helpers.md) */
#include "helper.h"
#include "helper_name.h"
#include <string.h>

/* the rule of app ids */
static bool id_ok(const char *s, size_t n)
{
    if (!n || n >= HELPER_NAME_MAX || s[0] == '-') return false;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return false;
    return true;
}

bool helper_name_ok(const char *name) { return helper_name_rule(name, strlen(name)); }

bool helper_path(const char *id, const char *name, char *out, size_t max)
{
    if (!id_ok(id, strlen(id)) || !helper_name_ok(name)) return false;
    const char *part[] = { HELPER_ROOT, id, "/" HELPER_DIR "/", name };
    size_t at = 0;
    for (unsigned i = 0; i < sizeof(part) / sizeof(part[0]); i++) {
        size_t n = strlen(part[i]);
        if (at + n >= max) return false;
        memcpy(out + at, part[i], n);
        at += n;
    }
    out[at] = 0;
    return true;
}

/* What follows "<root><id>/" in path, or NULL; the id's length in *len */
static const char *in_app(const char *path, size_t *len)
{
    size_t root = strlen(HELPER_ROOT);
    if (strncmp(path, HELPER_ROOT, root)) return NULL;
    const char *end = strchr(path + root, '/');
    if (!end || !id_ok(path + root, (size_t)(end - path) - root)) return NULL;
    *len = (size_t)(end - path) - root;
    return end + 1;
}

bool helper_path_id(const char *path, char *id)
{
    size_t len, dir = strlen(HELPER_DIR);
    const char *rest = in_app(path, &len);
    /* everything below libexec/ counts, so that no sub-folder of it is a way to run a helper as something else */
    if (!rest || strncmp(rest, HELPER_DIR, dir) || rest[dir] != '/') return false;
    memcpy(id, path + strlen(HELPER_ROOT), len);
    id[len] = 0;
    return true;
}

bool helper_own_file(const char *id, const char *path)
{
    size_t len;
    const char *rest = in_app(path, &len);
    return rest && *rest && strlen(id) == len && !strncmp(path + strlen(HELPER_ROOT), id, len);
}

bool helper_caller_ok(const char *exe, const char *id)
{
    size_t len, dir = strlen(HELPER_DIR);
    const char *rest = in_app(exe, &len);
    if (!rest || strlen(id) != len || strncmp(exe + strlen(HELPER_ROOT), id, len)) return false;
    if (!strcmp(rest, "app.elf")) return true;
    return !strncmp(rest, HELPER_DIR, dir) && rest[dir] == '/' && helper_name_ok(rest + dir + 1);
}
