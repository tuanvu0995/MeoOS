/* Trash: names, info file text and refusal rules (include/trashinfo.h). Pure string functions; nothing here
 * touches the file system. Builds unchanged on the host for tools/test_trashinfo.c. */
#include "trashinfo.h"
#include <string.h>

/* A bounded output string: put() keeps writing nothing once it is full, and done() reports that. */
struct out { char *buf; size_t max, len; bool full; };

static void put(struct out *o, const char *s, size_t n)
{
    if (o->full || o->len + n >= o->max) { o->full = true; return; }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}

static void puts_(struct out *o, const char *s) { put(o, s, strlen(s)); }

static void put_num(struct out *o, unsigned v, int min_digits)
{
    char d[10];
    int n = 0;
    do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = n; i < min_digits; i++) put(o, "0", 1);
    while (n) put(o, &d[--n], 1);
}

static int done(struct out *o)
{
    if (o->full || !o->max) return -1;
    o->buf[o->len] = 0;
    return (int)o->len;
}

static bool unreserved(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
}

static void put_encoded(struct out *o, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (unreserved(*p)) { put(o, (const char *)p, 1); continue; }
        char esc[3] = { '%', hex[*p >> 4], hex[*p & 15] };
        put(o, esc, 3);
    }
}

int trash_encode_path(const char *path, char *out, size_t max)
{
    struct out o = { out, max, 0, false };
    put_encoded(&o, path);
    return done(&o);
}

int trash_info_text(const char *path, const struct datetime *when, char *out, size_t max)
{
    struct out o = { out, max, 0, false };
    if (!*path) return -1;
    puts_(&o, "[Trash Info]\nPath=");
    put_encoded(&o, path);
    puts_(&o, "\nDeletionDate=");
    put_num(&o, when->year, 4);   puts_(&o, "-");
    put_num(&o, when->month, 2);  puts_(&o, "-");
    put_num(&o, when->day, 2);    puts_(&o, "T");
    put_num(&o, when->hour, 2);   puts_(&o, ":");
    put_num(&o, when->minute, 2); puts_(&o, ":");
    put_num(&o, when->second, 2); puts_(&o, "\n");
    return done(&o);
}

int trash_stored_name(const char *name, int attempt, size_t name_max, char *out, size_t max)
{
    struct out o = { out, max, 0, false };
    size_t keep = strlen(name), suffix = 0;
    if (!keep || strchr(name, '/') || attempt < 1 || attempt > TRASH_NAME_TRIES) return -1;
    if (attempt > 1) suffix = attempt < 10 ? 2 : attempt < 100 ? 3 : 4;         /* ".n" */
    if (name_max <= suffix) return -1;
    if (keep > name_max - suffix) {
        keep = name_max - suffix;
        while (keep && ((unsigned char)name[keep] & 0xC0) == 0x80) keep--;      /* not inside a character */
        if (!keep) return -1;
    }
    put(&o, name, keep);
    if (attempt > 1) { puts_(&o, "."); put_num(&o, (unsigned)attempt, 1); }
    return done(&o);
}

int trash_dir(const char *mount, const char *home, bool on_home_volume, unsigned uid, char *out, size_t max)
{
    struct out o = { out, max, 0, false };
    const char *base = on_home_volume ? home : mount;
    if (base[0] != '/') return -1;
    if (base[1]) puts_(&o, base);                   /* "/" itself adds nothing before the next "/" */
    puts_(&o, "/");
    if (on_home_volume) {
        puts_(&o, TRASH_HOME_DIR);
    } else {
        puts_(&o, TRASH_VOLUME_PREFIX);
        put_num(&o, uid, 1);
    }
    return done(&o);
}

/* The rest of path after the directory dir, or NULL when path is not inside dir ("" when it is dir). */
static const char *inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n == 1) return path + 1;                    /* dir is "/" */
    if (strncmp(path, dir, n)) return NULL;
    return path[n] == '/' ? path + n + 1 : path[n] ? NULL : path + n;
}

const char *trash_recorded_path(const char *abs, const char *mount, bool on_home_volume)
{
    const char *rest = on_home_volume ? NULL : inside(abs, mount);
    return rest ? rest : abs;
}

/* Is the first component of rest the name `name`, or (prefix) a name that starts with it? */
static bool first_is(const char *rest, const char *name, bool prefix)
{
    size_t n = strlen(name);
    if (strncmp(rest, name, n)) return false;
    return prefix || rest[n] == 0 || rest[n] == '/';
}

/* Does any component of abs have that name (or start with it)? */
static bool has_component(const char *abs, const char *name, bool prefix)
{
    for (const char *c = abs; (c = strchr(c, '/')) != NULL; )
        if (first_is(++c, name, prefix)) return true;
    return false;
}

bool trash_refused(const char *abs, const char *mount, const char *home)
{
    const char *rest;
    if (abs[0] != '/' || !abs[1] || !strcmp(abs, mount)) return true;
    if (inside(home, abs)) return true;                                 /* the home directory or one above it */
    /* The names of trash folders anywhere in the path, as the sandbox closes them (sbx_core_path): the trash
     * of any user on any volume, and with it a folder of the user's own that happens to have such a name. */
    if (has_component(abs, TRASH_HOME_DIR, false) || has_component(abs, TRASH_VOLUME_PREFIX, true)) return true;
    /* the shared ".Trash" of the specification, at the top of the volume */
    return (rest = inside(abs, mount)) && first_is(rest, ".Trash", false);
}
