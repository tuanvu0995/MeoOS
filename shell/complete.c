/* Suggestions and completion at the prompt: command names, options of the common commands, paths, and the
 * history line that starts like the typed one.
 *
 * Everything is bounded: a directory is read once per prompt (DIR_SCAN entries, DIR_BYTES of names), and names
 * with control characters or bytes that are not UTF-8 are left out, so a file name can never send an escape
 * sequence to the terminal. */
#include "cmdio.h"
#include "edit.h"
#include "proc.h"
#include "utf8.h"
#include "pathbuf.h"

/* Options that Tab knows. Only these commands; the others get no option completion. */
static const struct { const char *cmd, *options; } options[] = {
    { "ls", "-a -l" }, { "rm", "-f -r" }, { "cp", "-n -r" }, { "mv", "-n" }, { "mkdir", "-m -p" },
    { "grep", "-c -E -F -h -i -l -n -q -r -v" }, { "sort", "-n -r -u" }, { "uniq", "-c -d -u" },
    { "head", "-c -n" }, { "tail", "-c -n" }, { "wc", "-c -l -w" }, { "cut", "-c -d -f -s" },
    { "tr", "-c -d -s" }, { "tee", "-a" }, { "echo", "-e -n" }, { "uname", "-a -m -n -r -s -v" },
    { "date", "-s -u" }, { "kill", "-9" }, { "xxd", "-l -p" }, { "hexdump", "-C -n" },
};

/* Characters that a completed name needs a backslash in front of, outside quotes */
#define SPECIAL " \t\\'\"$`&;|<>#*?[]()!{}"

/* ---- names of a directory ---- */
static bool printable(const char *s)
{
    for (int i = 0, n = (int)strlen(s); i < n; ) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (k <= 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return false;
        i += k;
    }
    return true;
}

static int columns(const char *s)
{
    int w = 0;
    for (int i = 0, n = (int)strlen(s); i < n; ) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        w += k > 0 ? utf8_width(cp) : 1;
        i += k > 0 ? k : 1;
    }
    return w;
}

static void names_load(struct names *n, const char *dir)
{
    struct vdirent de;
    n->len = 0;
    n->loaded = true;
    n->partial = false;
    int fd = sh_opendir(dir);
    if (fd < 0) return;
    for (int seen = 0; vfs_readdir(fd, &de) > 0; ) {
        if (++seen > DIR_SCAN) { n->partial = true; break; }
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..") || !printable(de.name)) continue;
        int need = (int)strlen(de.name) + 2;
        if (n->len + need > n->max) { n->partial = true; continue; }
        n->buf[n->len] = de.type == VT_DIR ? 'd' : 'f';
        memcpy(n->buf + n->len + 1, de.name, (size_t)need - 1);
        n->len += need;
    }
    vfs_close(fd);
}

void assist_reset(struct assist *a)
{
    a->files.buf = a->files_buf;
    a->files.max = DIR_BYTES;
    a->apps.buf = a->apps_buf;
    a->apps.max = APPS_BYTES;
    a->files.loaded = a->apps.loaded = false;
    for (a->builtins = 0; shell_cmd_at(a->builtins); a->builtins++) { }
    for (a->programs = 0; proc_cmd_name(a->programs); a->programs++) { }
    for (int i = 0; i < STAT_SLOTS; i++) a->seen[i].path[0] = 0;
    a->hint[0] = 0;
    a->hint_shown = false;
    a->shown = 0;
}

/* "~" and "~/x" name the home directory */
static void expand(const char *path, const char *home, char *out, int max)
{
    if (path[0] == '~' && (!path[1] || path[1] == '/')) ksnprintf(out, (size_t)max, "%s%s", home, path + 1);
    else strlcpy(out, path, (size_t)max);
}

static struct names *list_dir(struct assist *a, const char *dir)
{
    if (!a->files.loaded || strcmp(a->dir, dir)) {
        strlcpy(a->dir, dir, sizeof(a->dir));
        names_load(&a->files, dir);
    }
    return &a->files;
}

bool assist_exists(struct assist *a, const char *path, const char *home)
{
    PATH_BUF(full);
    if (!full) return false;
    struct vstat st;
    if (strlen(path) + strlen(home) >= VPATH_MAX) return false;
    expand(path, home, full, VPATH_MAX);
    /* a name in the directory that was read for completion is answered from there */
    char *slash = strrchr(full, '/');
    const char *base = slash ? slash + 1 : full;
    if (a->files.loaded && !a->files.partial && *base) {
        int dirlen = slash ? (int)(slash - full) : 0;
        bool same = slash ? (dirlen ? !strncmp(a->dir, full, (size_t)dirlen) && !a->dir[dirlen] : !strcmp(a->dir, "/"))
                          : !strcmp(a->dir, ".");
        if (same && strcmp(base, ".") && strcmp(base, "..")) {
            for (int i = 0; i < a->files.len; i += (int)strlen(a->files.buf + i) + 1)
                if (!strcmp(a->files.buf + i + 1, base)) return true;
            return false;
        }
    }
    for (int i = 0; i < STAT_SLOTS; i++)
        if (a->seen[i].path[0] && !strcmp(a->seen[i].path, full)) return a->seen[i].exists;
    int slot = a->next_seen++ % STAT_SLOTS;
    if (strlen(full) < SEEN_PATH_MAX) strlcpy(a->seen[slot].path, full, SEEN_PATH_MAX);
    else a->seen[slot].path[0] = 0;
    return a->seen[slot].exists = !sh_lstat(full, &st);
}

/* ---- the candidates for one word ---- */
struct source {
    struct assist *a;
    const struct names *files;      /* paths; NULL for commands and options */
    const char *options;            /* "-a -l"; NULL otherwise */
    bool commands;
    const char *base;               /* what the names must start with */
};

/* Names are handed out one by one: *i is the position, 0 to begin with. Returns false at the end. */
static bool next_name(const struct source *s, int *i, char *name, int max, bool *isdir)
{
    *isdir = false;
    if (s->files) {
        if (*i >= s->files->len) return false;
        const char *e = s->files->buf + *i;
        *isdir = e[0] == 'd';
        strlcpy(name, e + 1, (size_t)max);
        *i += (int)strlen(e) + 1;
        return true;
    }
    if (s->options) {
        const char *p = s->options + *i;
        while (*p == ' ') p++;
        if (!*p) return false;
        int n = (int)strcspn(p, " ");
        strlcpy(name, p, (size_t)(n + 1 < max ? n + 1 : max));
        *i = (int)(p - s->options) + n;
        return true;
    }
    /* commands: the shell's words, its command tables, the programs, the installed apps */
    int k = *i;
    const char *w = NULL;
    int words = 0, builtin = s->a->builtins, programs = s->a->programs;
    while (sh_word_at(words)) words++;
    if (k < words) w = sh_word_at(k);
    else if (k - words < builtin) w = shell_cmd_at(k - words)->name;
    else if (k - words - builtin < programs) w = proc_cmd_name(k - words - builtin);
    else {
        struct names *apps = &s->a->apps;
        if (!apps->loaded) names_load(apps, "/data/apps");
        int at = k - words - builtin - programs, pos = 0;
        while (pos < apps->len && at--) pos += (int)strlen(apps->buf + pos) + 1;
        if (pos >= apps->len) return false;
        w = apps->buf + pos + 1;
    }
    *i = k + 1;
    strlcpy(name, w, (size_t)max);
    return true;
}

static bool matches(const struct source *s, const char *name)
{
    if (name[0] == '.' && s->files && s->base[0] != '.') return false;       /* hidden unless asked for */
    return !strncmp(name, s->base, strlen(s->base));
}

/* The smallest match above `after`, in byte order: a sorted walk without a list, and without doubles */
static bool next_match(const struct source *s, const char *after, char *out, bool *outdir)
{
    char name[VNAME_MAX];
    bool isdir, found = false;
    for (int i = 0; next_name(s, &i, name, sizeof(name), &isdir); ) {
        if (!matches(s, name) || strcmp(name, after) <= 0 || (found && strcmp(name, out) >= 0)) continue;
        strlcpy(out, name, VNAME_MAX);
        *outdir = isdir;
        found = true;
    }
    return found;
}

int assist_command(struct assist *a, const char *name)
{
    struct source s = { a, NULL, NULL, true, name };
    char other[VNAME_MAX];
    bool isdir;
    int got = 0;
    for (int i = 0; next_name(&s, &i, other, sizeof(other), &isdir); ) {
        if (!strcmp(other, name)) return 2;
        if (matches(&s, other)) got = 1;
    }
    /* for a developer shell, the tools on the disk too (docs/packages/developer-tools.md) */
    PATH_BUF(path);
    if (path && task_developer() && proc_resolve(name, path, VPATH_MAX)) return 2;
    return got;
}

/* What can stand for this word. False: nothing is offered for it. */
static bool source_for(struct assist *a, const struct word *w, const char *home, struct source *s,
                       char *dir, int max)
{
    if (!w->literal || w->dangling) return false;
    memset(s, 0, sizeof(*s));
    s->a = a;
    s->base = w->value;
    if (w->command && !strchr(w->value, '/')) {
        s->commands = true;
        return w->value[0] != 0;
    }
    if (!w->redirect && w->value[0] == '-') {
        for (unsigned i = 0; i < sizeof(options) / sizeof(options[0]); i++)
            if (!strcmp(options[i].cmd, w->cmd)) s->options = options[i].options;
        return s->options != NULL;
    }
    if (!strcmp(w->value, "~")) return false;
    const char *slash = strrchr(w->value, '/');
    if (slash) {
        PATH_BUF(shown);
        if (!shown) return false;
        int n = slash == w->value ? 1 : (int)(slash - w->value);
        if (n >= (int)VPATH_MAX) return false;
        memcpy(shown, w->value, (size_t)n);
        shown[n] = 0;
        if (strlen(shown) + strlen(home) >= (size_t)max) return false;
        expand(shown, home, dir, max);
        s->base = slash + 1;
    } else {
        strlcpy(dir, ".", (size_t)max);
    }
    s->files = list_dir(a, dir);
    return true;
}

/* Append n bytes of a name to out, quoted for where it goes. Whole characters only; returns the length. */
static int quoted(char *out, int len, int max, const char *s, int n, char quote, bool first)
{
    for (int i = 0; i < n; ) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (k <= 0) break;                                  /* a part of a character */
        char c = s[i];
        bool slash = quote == '"' ? c == '"' || c == '\\' || c == '$' || c == '`'
                                  : !quote && (strchr(SPECIAL, c) || (first && !i && c == '~'));
        if (quote == '\'' && c == '\'') {                   /* close, quoted quote, open again */
            if (len + 4 >= max) break;
            memcpy(out + len, "'\\''", 4);
            len += 4;
        } else {
            if (len + k + (slash ? 1 : 0) >= max) break;
            if (slash) out[len++] = '\\';
            memcpy(out + len, s + i, (size_t)k);
            len += k;
        }
        i += k;
    }
    out[len] = 0;
    return len;
}

/* What follows a name that is complete */
static void finish(char *out, int len, int max, bool isdir, char quote)
{
    if (isdir) { if (len + 1 < max) strlcpy(out + len, "/", (size_t)(max - len)); return; }
    if (len + 2 >= max) return;
    if (quote) out[len++] = quote;
    out[len++] = ' ';
    out[len] = 0;
}

void assist_hint(struct assist *a, const char *line, int len, const struct history *hist, const char *home)
{
    struct word *w = &a->word;
    struct source s;
    char name[VNAME_MAX];
    PATH_BUF(dir);
    if (!dir) return;
    bool isdir = false;
    a->hint[0] = 0;
    if (!len) return;
    const char *newest = NULL;
    for (int i = 0, at = 0; i < hist->count; i++, at += (int)strlen(hist->buf + at) + 1)
        if (!strncmp(hist->buf + at, line, (size_t)len) && hist->buf[at + len]) newest = hist->buf + at;
    if (newest) {
        strlcpy(a->hint, newest + len, sizeof(a->hint));
        return;
    }
    hl_scan(a, line, len, home, true, NULL, w);
    if (!source_for(a, w, home, &s, dir, VPATH_MAX) || !s.base[0]) return;
    if (s.commands && assist_command(a, s.base) == 2) return;           /* it is one already */
    if (!next_match(&s, "", name, &isdir)) return;
    int n = quoted(a->hint, 0, LINE_MAX - len, name + strlen(s.base), (int)strlen(name + strlen(s.base)), w->quote, false);
    if (isdir && n + 1 < LINE_MAX - len) strlcpy(a->hint + n, "/", sizeof(a->hint) - (size_t)n);
}

#define LIST_MAX 60                 /* choices shown */

static void list(struct tty *t, const struct source *s, int count, int widest, int width)
{
    char name[VNAME_MAX], last[VNAME_MAX] = "";
    bool isdir;
    int cell = widest + 3, per = (width ? width : 80) / cell, col = 0, shown = 0;
    if (per < 1) per = 1;
    tputs(t, "\n");
    while (shown < LIST_MAX && next_match(s, last, name, &isdir)) {
        int w = columns(name) + isdir;
        tprintf(t, "%s%s", name, isdir ? "/" : "");
        if (++col >= per) { tputs(t, "\n"); col = 0; }
        else while (w++ < cell) tputs(t, " ");
        strlcpy(last, name, sizeof(last));
        shown++;
    }
    if (col) tputs(t, "\n");
    if (shown == LIST_MAX && count > shown) tputs(t, "...\n");
}

bool assist_complete(struct assist *a, struct tty *t, const char *line, int pos, const char *home, int width,
                     bool show, char *out, int max)
{
    struct word *w = &a->word;
    struct source s;
    char *const name = a->name, *const common = a->common, *const last = a->last;
    last[0] = 0;
    PATH_BUF(dir);
    if (!dir) return false;
    bool isdir, onlydir = false;
    int count = 0, widest = 0, same = 0;
    out[0] = 0;
    hl_scan(a, line, pos, home, true, NULL, w);
    if (w->command && !w->value[0]) return false;                 /* a blank line: not every command there is */
    if (!source_for(a, w, home, &s, dir, VPATH_MAX)) return false;
    while (count <= LIST_MAX && next_match(&s, last, name, &isdir)) {
        if (!count) { strlcpy(common, name, VNAME_MAX); same = (int)strlen(name); onlydir = isdir; }
        int k = 0;
        while (k < same && name[k] == common[k]) k++;
        same = k;
        if (columns(name) + isdir > widest) widest = columns(name) + isdir;
        strlcpy(last, name, VNAME_MAX);
        count++;
    }
    if (!count) return false;
    int base = (int)strlen(s.base);
    /* not all of them were looked at, or not all names were kept: nothing is certain */
    bool partial = count > LIST_MAX || (s.files && s.files->partial);
    if (partial) same = base;
    int n = quoted(out, 0, max, common + base, same - base, w->quote, !w->value[0]);
    if (count == 1 && !partial) finish(out, n, max, onlydir, w->quote);
    if (out[0] || !show) return false;
    list(t, &s, count, widest, width);
    return true;
}
