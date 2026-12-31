/* File commands */
#include "cmdio.h"
#include "kernel.h"
#include "clock.h"
#include "shell.h"
#include "proc.h"
#include "vfs.h"
#include "pathbuf.h"
#include "users.h"
#include "utf8.h"

#define perr cmd_perr

static int cmd_pwd(struct tty *t, int argc, char **argv)
{
    tprintf(t, "%s\n", current_task->cwd);
    return 0;
}

static int cmd_cd(struct tty *t, int argc, char **argv)
{
    struct user u;
    const char *dir = argc > 1 ? argv[1] : user_by_uid(current_task->uid, &u) ? "/" : u.home;
    PATH_BUF(text);
    PATH_BUF(real);
    if (!text || !real) return perr(t, "cd", dir, VE_NOMEM);
    int r = vfs_resolve(dir, text);     /* ".." on the text: "cd link/.." comes back to where one was */
    if (!r) r = sh_path(text, true, real);
    if (!r) r = vfs_chdir(real);
    if (r) { tprintf(t, "-sh: cd: %s: %s\n", dir, vfs_strerror(r)); return -1; }
    return 0;
}

/* "drwxr-xr-x" */
static void mode_string(uint8_t type, uint16_t mode, char *out)
{
    static const char bits[] = "rwxrwxrwx";
    out[0] = type == VT_DIR ? 'd' : type == VT_DEV ? 'c' : type == VT_LINK ? 'l' : type == VT_FIFO ? 'p' : type == VT_SOCK ? 's' : '-';
    for (int i = 0; i < 9; i++) out[1 + i] = (mode & (0400 >> i)) ? bits[i] : '-';
    if (mode & 01000) out[9] = (mode & 1) ? 't' : 'T';
    out[10] = 0;
}

/* uid -> name with a one-entry cache: listings usually repeat the same owner */
static const char *owner_name(uint16_t uid)
{
    static struct user cached;
    static bool valid;
    static char number[8];
    if (valid && cached.uid == uid) return cached.name;
    if (!user_by_uid(uid, &cached)) { valid = true; return cached.name; }
    valid = false;
    ksnprintf(number, sizeof(number), "%u", (unsigned)uid);
    return number;
}

/* What a link names, for "ls -l" and "stat"; "?" when it cannot be read or does not fit. */
static const char *link_target(const char *dir, const char *name, char *out, size_t cap)
{
    PATH_BUF(path);
    if (!path || (name && ksnprintf(path, VPATH_MAX, "%s/%s", strcmp(dir, "/") ? dir : "", name) >= VPATH_MAX))
        return "?";
    int n = vfs_readlink(name ? path : dir, out, cap - 1);
    if (n < 0) return "?";
    out[n] = 0;
    return out;
}

/* One entry. On a terminal the names share a line, two spaces apart ('lead': not the first of the line);
 * into a pipe or a file they go one per line. */
static void ls_entry(struct tty *t, const struct vdirent *de, bool lng, bool column, bool lead, const char *dir, bool itself)
{
    PATH_BUF(target);                   /* of a link; without memory it is listed as "?" */
    const char *on = "", *off = "";
    if (column && de->type == VT_DIR) { on = "\x1b[1;34m"; off = "\x1b[0m"; }
    if (column && de->type == VT_DEV) { on = "\x1b[1;33m"; off = "\x1b[0m"; }
    if (column && de->type == VT_LINK) { on = "\x1b[1;36m"; off = "\x1b[0m"; }
    if (lng) {
        char mode[11], owner[USER_NAME_MAX];
        mode_string(de->type, de->mode, mode);
        strlcpy(owner, owner_name(de->uid), sizeof(owner));
        tprintf(t, "%s 1 %-8s %-8s %8llu %s%s%s", mode, owner, owner_name(de->gid), (unsigned long long)de->size, on, de->name, off);
        /* itself: the entry is the path asked for, and dir is where it really is */
        if (de->type == VT_LINK) tprintf(t, " -> %s", target ? link_target(dir, itself ? NULL : de->name, target, VPATH_MAX) : "?");
        tputs(t, "\n");
    } else if (column) {
        tprintf(t, "%s%s%s%s", lead ? "  " : "", on, de->name, off);
    } else {
        tprintf(t, "%s\n", de->name);
    }
}

/* By name, in byte order (shell sort: no stack, no extra memory) */
static void sort_entries(struct vdirent *list, int n)
{
    for (int gap = n / 2; gap; gap /= 2)
        for (int i = gap; i < n; i++) {
            struct vdirent x = list[i];
            int j = i;
            for (; j >= gap && strcmp(list[j - gap].name, x.name) > 0; j -= gap) list[j] = list[j - gap];
            list[j] = x;
        }
}

static int ls_path(struct tty *t, const char *path, bool lng, bool all, bool header)
{
    struct vstat st;
    struct vdirent de;
    bool column = t == t->term && !t->pipe;     /* a terminal: colors, and names side by side */
    PATH_BUF(real);
    if (!real) return perr(t, "ls", path, VE_NOMEM);
    int r = sh_path(path, false, real);
    if (!r) r = vfs_stat(real, &st);
    if (r) return perr(t, "ls", path, r);
    if (st.type == VT_LINK && !lng) {
        /* without -l a link is listed as what it leads to; one that leads nowhere stays itself */
        struct vstat to;
        PATH_BUF(behind);
        if (behind && !sh_path(path, true, behind) && !vfs_stat(behind, &to)) {
            st = to;
            strlcpy(real, behind, VPATH_MAX);
        }
    }
    if (st.type != VT_DIR) {
        strlcpy(de.name, path, sizeof(de.name));
        de.size = st.size;
        de.type = st.type;
        de.uid = st.uid; de.gid = st.gid; de.mode = st.mode;
        ls_entry(t, &de, lng, column, false, real, true);
        if (!lng && column) tputs(t, "\n");
        return 0;
    }
    int fd = vfs_opendir(real);
    if (fd < 0) return perr(t, "ls", path, fd);
    if (header) tprintf(t, "%s:\n", path);
    int count = 0;
    if (all) {
        de.size = 0; de.type = VT_DIR;
        de.uid = st.uid; de.gid = st.gid; de.mode = st.mode;
        strlcpy(de.name, ".", sizeof(de.name));  ls_entry(t, &de, lng, column, false, real, false);
        strlcpy(de.name, "..", sizeof(de.name)); ls_entry(t, &de, lng, column, true, real, false);
        count = 2;
    }
    /* A file system hands out names in an order of its own: they are collected and sorted. A directory too
     * large for that is still listed, unsorted. */
    struct vdirent *list = NULL;
    int n = 0, room = 0;
    bool full = false;
    while (!full && (r = vfs_readdir(fd, &de)) > 0) {
        if (!all && de.name[0] == '.') continue;
        if (n == room) {
            struct vdirent *more = krealloc(list, (size_t)(room ? 2 * room : 16) * sizeof(*list));
            if (!more) { full = true; continue; }           /* de is printed below */
            list = more;
            room = room ? 2 * room : 16;
        }
        list[n++] = de;
    }
    sort_entries(list, n);
    for (int i = 0; i < n; i++, count++) ls_entry(t, &list[i], lng, column, count > 0, real, false);
    kfree(list);
    while (full) {
        ls_entry(t, &de, lng, column, count++ > 0, real, false);
        do r = vfs_readdir(fd, &de); while (r > 0 && !all && de.name[0] == '.');
        full = r > 0;
    }
    vfs_close(fd);
    if (!lng && count && column) tputs(t, "\n");
    return r < 0 ? perr(t, "ls", path, r) : 0;
}

static int cmd_ls(struct tty *t, int argc, char **argv)
{
    bool lng = false, all = false;
    int first = 1, rc = 0;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        for (const char *f = argv[first] + 1; *f; f++) {
            if (*f == 'l') lng = true;
            else if (*f == 'a') all = true;
            else return USAGE;
        }
    }
    if (first == argc) return ls_path(t, ".", lng, all, false);
    for (int i = first; i < argc; i++) {
        if (ls_path(t, argv[i], lng, all, argc - first > 1)) rc = -1;
    }
    return rc;
}

/* Copy a file, or the piped input (path NULL), to the output a block at a time */
static int cat_stream(struct tty *t, const char *path)
{
    struct cin in;
    int n, rc = 0;
    if (cin_open(&in, t, "cat", path)) return 1;
    while ((n = cin_fill(&in)) > 0) {
        t->write(t, in.buf, n);
        in.pos = in.n;
        if (t->gone && *t->gone) break;     /* nobody reads the output any more */
        task_yield();                       /* /dev/zero never ends: let the services run */
    }
    if (in.intr) rc = ST_INTR;
    cin_close(&in);
    return rc;
}

/* cat with no file: copy the terminal to the output until Ctrl-D, like "cat > file" on Unix.
 * The text is UTF-8: a character is taken, rubbed out and written whole (see "typed text" in shell.c). */
static int cat_terminal(struct tty *t)
{
    struct tty *term = t->term;
    struct utf8_in in = { 0 };
    char line[128], ch[4];
    int len = 0;
    for (;;) {
        int c = tty_getc(term), n = 1;
        if (c == 0x04 || c == 0x03 || c < 0) {
            if (len) t->write(t, line, len);
            if (c == 0x03) tputs(term, "^C");
            if (t != term || c == 0x03) tputs(term, "\n");
            return 0;
        }
        if (c >= 0x80) {
            uint32_t cp;
            n = utf8_feed(&in, c, ch, &cp);
            if (n <= 0 || cp < 0xA0) continue;          /* not whole yet, not UTF-8, or a C1 control */
        } else {
            utf8_reset(&in);
            if (c == 0x7F || c == 0x08) {
                int cols;
                if (len) for (len = utf8_last_unit(line, len, &cols); cols > 0; cols--) tputs(term, "\b \b");
                continue;
            }
            if (c == '\r') c = '\n';
            if (c != '\n' && c < 0x20) continue;
            ch[0] = (char)c;
        }
        if (len + n > (int)sizeof(line)) {              /* no room for the whole character: pass the line on first */
            if (t != term) t->write(t, line, len);
            len = 0;
        }
        term->write(term, ch, n);
        memcpy(line + len, ch, (size_t)n);
        len += n;
        if (c == '\n') {
            t->write(t, line, len);
            len = 0;
        }
    }
}

static int cmd_cat(struct tty *t, int argc, char **argv)
{
    int rc = 0;
    if (argc == 1) return t->pipe ? cat_stream(t, NULL) : cat_terminal(t);
    for (int i = 1; i < argc && rc != ST_INTR; i++) {
        int r = strcmp(argv[i], "-") ? cat_stream(t, argv[i]) : t->pipe ? cat_stream(t, NULL) : cat_terminal(t);
        if (r) rc = r;
    }
    return rc;
}

static int cmd_touch(struct tty *t, int argc, char **argv)
{
    if (argc < 2) return USAGE;
    for (int i = 1; i < argc; i++) {
        int fd = sh_open(argv[i], VO_WRITE | VO_CREAT);
        if (fd < 0) return perr(t, "touch", argv[i], fd);
        vfs_close(fd);
    }
    return 0;
}

static int cmd_mkdir(struct tty *t, int argc, char **argv)
{
    bool parents = false;
    int first = 1, mode = 0755;
    for (; first < argc && argv[first][0] == '-'; first++) {
        if (!strcmp(argv[first], "-p")) parents = true;
        else if (!strcmp(argv[first], "-m") && first + 1 < argc) {      /* -m MODE, octal */
            mode = 0;
            for (const char *d = argv[++first]; *d; d++) { if (*d < '0' || *d > '7') return USAGE; mode = mode * 8 + (*d - '0'); }
        } else return USAGE;
    }
    if (first >= argc) return USAGE;
    for (int i = first; i < argc; i++) {
        int r;
        PATH_BUF(abs);
        if (!abs) return perr(t, "mkdir", argv[i], VE_NOMEM);
        if (parents) {
            PATH_BUF(part);
            if (!part) return perr(t, "mkdir", argv[i], VE_NOMEM);
            r = !argv[i][0] ? VE_NOENT : strlcpy(part, argv[i], VPATH_MAX) >= VPATH_MAX ? VE_NAMETOOLONG : 0;
            for (char *p = part + 1; !r; p++) {
                if (*p && *p != '/') continue;
                char save = *p;
                *p = 0;
                r = sh_path(part, false, abs);
                if (!r) r = vfs_mkdir(abs);
                /* a folder that is there is fine, also where one may not make any ("/home" of "/home/ann/x") */
                struct vstat st;
                if (r && !vfs_stat(abs, &st) && st.type == VT_DIR) r = 0;
                *p = save;
                if (!save) break;
            }
        } else {
            r = sh_path(argv[i], false, abs);
            if (!r) r = vfs_mkdir_mode(abs, (uint16_t)mode);
        }
        if (r) return perr(t, "mkdir", argv[i], r);
    }
    return 0;
}

static int cmd_rmdir(struct tty *t, int argc, char **argv)
{
    if (argc < 2) return USAGE;
    for (int i = 1; i < argc; i++) {
        PATH_BUF(abs);
        if (!abs) return perr(t, "rmdir", argv[i], VE_NOMEM);
        struct vstat st;
        int r = sh_path_own(argv[i], abs);
        if (!r) r = vfs_stat(abs, &st);
        if (!r && st.type != VT_DIR) r = VE_NOTDIR;
        if (!r) r = vfs_remove(abs);
        if (r) return perr(t, "rmdir", argv[i], r);
    }
    return 0;
}

/* Remove a tree. 'path' is a VPATH_MAX buffer that is extended and restored in place. No recursion: a path of
 * full length is some 500 folders deep, far more than the stack holds. Down into the first folder found, up
 * again when a folder is empty. */
static int rm_tree(char *path)
{
    struct vdirent de;
    size_t top = strlen(path), len = top;
    int r = 0;
    while (!r) {
        int fd = vfs_opendir(path);
        if (fd < 0) { r = fd; break; }
        int got = vfs_readdir(fd, &de);
        vfs_close(fd);
        if (got < 0) r = got;
        else if (got) {
            size_t n = strlen(de.name);
            if (len + 1 + n >= VPATH_MAX) { r = VE_NAMETOOLONG; break; }
            path[len] = '/';
            strcpy(path + len + 1, de.name);
            if (de.type == VT_DIR) len += 1 + n;
            else { r = vfs_remove(path); path[len] = 0; }
        } else {
            r = vfs_remove(path);
            if (len == top) break;
            while (path[len] != '/') len--;
            path[len] = 0;
        }
    }
    path[top] = 0;
    return r;
}

static int cmd_rm(struct tty *t, int argc, char **argv)
{
    bool recursive = false, force = false;
    int first = 1, rc = 0;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        for (const char *f = argv[first] + 1; *f; f++) {
            if (*f == 'r' || *f == 'R') recursive = true;
            else if (*f == 'f') force = true;
            else return USAGE;
        }
    }
    if (first == argc) return force ? 0 : USAGE;
    for (int i = first; i < argc; i++) {
        PATH_BUF(abs);
        if (!abs) return perr(t, "rm", argv[i], VE_NOMEM);
        struct vstat st;
        int r = sh_path_own(argv[i], abs);
        if (!r) r = vfs_stat(abs, &st);
        if (!r && st.type == VT_DIR) r = recursive ? (strcmp(abs, "/") ? rm_tree(abs) : VE_ACCES) : VE_ISDIR;
        else if (!r) r = vfs_remove(abs);
        if (r && !(force && r == VE_NOENT)) { perr(t, "rm", argv[i], r); rc = -1; }
    }
    return rc;
}

/* The path a source gets below the directory dst: dst/basename(src) */
static int target_path(const char *src, const char *dst, char *out)
{
    PATH_BUF(name);
    if (!name) return VE_NOMEM;
    size_t len = strlcpy(name, src, VPATH_MAX);
    if (len >= VPATH_MAX) return VE_NAMETOOLONG;
    while (len > 1 && name[len - 1] == '/') name[--len] = 0;
    if (ksnprintf(out, VPATH_MAX, "%s%s%s", dst, dst[strlen(dst) - 1] == '/' ? "" : "/", path_basename(name)) >= VPATH_MAX)
        return VE_NAMETOOLONG;
    return 0;
}

static bool is_dir(const char *path)
{
    struct vstat st;
    return !sh_stat(path, &st) && st.type == VT_DIR;
}

/* Make the empty file behind out share all blocks of the one behind in, so the copy takes no data space (SenFS).
 * False where that cannot be done (littlefs, a source that is not a file of the disk, any failure): out may then
 * hold a part, and the positions of both are still at the start, so a plain copy writes it all and reports what
 * is really wrong. */
static bool clone_file(int in, int out)
{
    proc_writeback_file(in);                /* what mappings have written is not all on the disk yet */
    return vfs_copy(in, 0, out, 0, 0, true) >= 0;
}

/* Copy one file: as shared blocks, else in pieces of CMD_IOBUF bytes (buf). Returns 0 or 1 after a message. */
static int copy_file(struct tty *t, const char *src, const char *dst, char *buf, int how)
{
    PATH_BUF(a);
    PATH_BUF(b);
    if (!a || !b) return perr(t, "cp", src, VE_NOMEM);
    int in, out, r = sh_path(src, true, a);
    if (r) return perr(t, "cp", src, r);
    if ((r = sh_path(dst, how != VO_EXCL, b))) return perr(t, "cp", dst, r);
    if (!strcmp(a, b)) {
        cmd_err(t, "cp: '%s' and '%s' are the same file", src, dst);
        return 1;
    }
    in = vfs_open(a, VO_READ);
    if (in < 0) return perr(t, "cp", src, in);
    out = vfs_open(b, VO_WRITE | VO_CREAT | how);                /* VO_TRUNC, or VO_EXCL for cp -n */
    if (out < 0) { vfs_close(in); return perr(t, "cp", dst, out); }
    int n = 0;
    bool cloned = clone_file(in, out);
    while (!cloned && (n = vfs_read(in, buf, CMD_IOBUF)) > 0) {
        int w = vfs_write(out, buf, (uint32_t)n);
        if (w != n) { n = w < 0 ? w : VE_NOSPC; break; }
        if (cmd_interrupted(t)) { vfs_close(in); vfs_close(out); return ST_INTR; }
    }
    vfs_close(in);
    r = vfs_close(out);
    if (n < 0) return perr(t, "cp", n == VE_NOSPC ? dst : src, n);
    return r ? perr(t, "cp", dst, r) : 0;
}

/* Copy a directory tree. src and dst are VPATH_MAX buffers that are extended and restored in place. */
static int copy_tree(struct tty *t, char *src, char *dst, char *buf, int depth, int how)
{
    struct vdirent de;
    if (depth >= WALK_DEPTH) { cmd_err(t, "cp: %s: directories nested too deeply (max %d)", src, WALK_DEPTH); return 1; }
    struct vstat there;
    int r = vfs_mkdir(dst), rc = 0;
    /* a folder that is really there is merged into; a link to one is not entered */
    if (r && !(r == VE_EXIST && !vfs_stat(dst, &there) && there.type == VT_DIR)) return perr(t, "cp", dst, r);
    int fd = vfs_opendir(src);
    if (fd < 0) return perr(t, "cp", src, fd);
    size_t sl = strlen(src), dl = strlen(dst);
    while (rc != ST_INTR && vfs_readdir(fd, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        size_t nl = strlen(de.name);
        if (sl + nl + 2 > VPATH_MAX || dl + nl + 2 > VPATH_MAX) { rc = perr(t, "cp", de.name, VE_NAMETOOLONG); continue; }
        src[sl] = '/'; strcpy(src + sl + 1, de.name);
        dst[dl] = '/'; strcpy(dst + dl + 1, de.name);
        /* a link at the destination is replaced, not written through (cp -n leaves it) */
        if ((de.type == VT_FILE || de.type == VT_DIR) && how != VO_EXCL && !vfs_stat(dst, &there) && there.type == VT_LINK
            && (r = vfs_remove(dst))) rc = perr(t, "cp", dst, r);
        if (de.type == VT_LINK) tprintf(t, "cp: %s: symbolic link, not copied\n", src);
        r = de.type == VT_DIR ? copy_tree(t, src, dst, buf, depth + 1, how) : de.type == VT_FILE ? copy_file(t, src, dst, buf, how)
            : de.type == VT_LINK ? 1 : 0;
        if (r) rc = r;
        src[sl] = 0;
        dst[dl] = 0;
    }
    vfs_close(fd);
    return rc;
}

static int cmd_cp(struct tty *t, int argc, char **argv)
{
    uint32_t fl;
    int first = cmd_getopt(t, argc, argv, "rRn", &fl, NULL), rc = 0;
    if (first < 0 || argc - first < 2) return USAGE;
    const char *dst = argv[argc - 1];
    bool into = is_dir(dst);
    if (argc - first > 2 && !into) { cmd_err(t, "cp: target '%s' is not a directory", dst); return 1; }
    char *buf = kmalloc(CMD_IOBUF + 3 * VPATH_MAX);
    if (!buf) { cmd_err(t, "cp: out of memory"); return 1; }
    char *to = buf + CMD_IOBUF, *from = to + VPATH_MAX, *abs = from + VPATH_MAX;
    int how = (fl & 4) ? VO_EXCL : VO_TRUNC;                            /* -n: never replace an existing file */
    for (int i = first; i < argc - 1 && rc != ST_INTR; i++) {
        struct vstat st;
        int r = sh_stat(argv[i], &st);
        if (!r) r = into ? target_path(argv[i], dst, to) : strlcpy(to, dst, VPATH_MAX) >= VPATH_MAX ? VE_NAMETOOLONG : 0;
        if (r) { rc = perr(t, "cp", argv[i], r); continue; }
        if (st.type != VT_DIR) { r = copy_file(t, argv[i], to, buf, how); if (r) rc = r; continue; }
        if (!(fl & 3)) { cmd_err(t, "cp: -r not specified; omitting directory '%s'", argv[i]); rc = 1; continue; }
        struct vstat own;
        if (!sh_lstat(argv[i], &own) && own.type == VT_LINK) {
            cmd_err(t, "cp: %s: symbolic link, not copied", argv[i]);
            rc = 1;
            continue;
        }
        r = sh_path(argv[i], true, from);
        /* a destination the user named is followed; d/src, made up from "cp -r src d/", is not */
        if (!r) r = sh_path(to, !into, abs);
        if (r) { rc = perr(t, "cp", argv[i], r); continue; }
        size_t fl_len = strlen(from);
        if (!strncmp(abs, from, fl_len) && (abs[fl_len] == '/' || !abs[fl_len] || fl_len == 1)) {
            cmd_err(t, "cp: cannot copy a directory, '%s', into itself, '%s'", argv[i], to);
            rc = 1;
            continue;
        }
        strcpy(to, abs);
        r = copy_tree(t, from, to, buf, 0, how);
        if (r) rc = r;
    }
    kfree(buf);
    return rc;
}

/* ---- mv from one volume to another: a rename cannot do it, so copy, flush, and only then remove the source ---- */

/* The mode and owner of the source; only root can give the copy to another user */
static void keep_meta(const char *path, const struct vstat *st)
{
    vfs_chown(path, st->uid, st->gid);
    vfs_chmod(path, st->mode);
}

/* Copy src to dst, which does not exist. Both are VPATH_MAX buffers, extended and restored in place. Anything
 * that cannot be copied fails the whole copy: the source is removed after it. */
static int copy_exact(struct tty *t, char *src, char *dst, char *buf, int depth)
{
    struct vstat st;
    int r = vfs_stat(src, &st);
    if (r) return perr(t, "mv", src, r);
    if (st.type != VT_FILE && st.type != VT_DIR) {
        cmd_err(t, "mv: %s: symbolic link, cannot be moved to another volume", src);
        return 1;
    }
    if (st.type == VT_FILE) {
        r = copy_file(t, src, dst, buf, VO_EXCL);
        if (!r) keep_meta(dst, &st);
        return r;
    }
    if (depth >= WALK_DEPTH) { cmd_err(t, "mv: %s: directories nested too deeply (max %d)", src, WALK_DEPTH); return 1; }
    if ((r = vfs_mkdir(dst))) return perr(t, "mv", dst, r);
    int fd = vfs_opendir(src);
    if (fd < 0) return perr(t, "mv", src, fd);
    size_t sl = strlen(src), dl = strlen(dst);
    struct vdirent de;
    int rc = 0, more = 0;
    while (!rc && (more = vfs_readdir(fd, &de)) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        size_t nl = strlen(de.name);
        if (sl + nl + 2 > VPATH_MAX || dl + nl + 2 > VPATH_MAX) { rc = perr(t, "mv", de.name, VE_NAMETOOLONG); break; }
        src[sl] = '/'; strcpy(src + sl + 1, de.name);
        dst[dl] = '/'; strcpy(dst + dl + 1, de.name);
        rc = copy_exact(t, src, dst, buf, depth + 1);
        src[sl] = 0;
        dst[dl] = 0;
    }
    vfs_close(fd);
    if (!rc && more < 0) rc = perr(t, "mv", src, more);
    if (!rc) keep_meta(dst, &st);               /* last: a folder without write permission is filled first */
    return rc;
}

/* from and to are absolute paths on different volumes. The copy gets its name only when it is complete. */
static int move_across(struct tty *t, const char *from, const char *to, bool noclobber)
{
    struct vstat src, dst;
    int r = vfs_stat(from, &src);
    if (r) return perr(t, "mv", from, r);
    bool replaces = !vfs_stat(to, &dst);
    if (replaces && noclobber) return perr(t, "mv", to, VE_EXIST);
    if (replaces && (src.type == VT_DIR) != (dst.type == VT_DIR))
        return perr(t, "mv", to, dst.type == VT_DIR ? VE_ISDIR : VE_NOTDIR);
    char *buf = kmalloc(CMD_IOBUF + 2 * VPATH_MAX);
    if (!buf) { cmd_err(t, "mv: out of memory"); return 1; }
    char *a = buf + CMD_IOBUF, *part = a + VPATH_MAX;
    strlcpy(a, from, VPATH_MAX);
    struct vstat there;
    r = ksnprintf(part, VPATH_MAX, "%s.part", to) >= VPATH_MAX ? VE_NAMETOOLONG : !vfs_stat(part, &there) ? VE_EXIST : 0;
    if (r) {
        r = perr(t, "mv", to, r);
    } else {
        r = copy_exact(t, a, part, buf, 0);
        if (!r && (r = vfs_sync())) r = perr(t, "mv", to, r);
        /* rename replaces a file, and an empty folder once it is removed; a folder with files stays */
        if (!r && replaces && dst.type == VT_DIR && (r = vfs_remove(to))) r = perr(t, "mv", to, r);
        if (!r && (r = vfs_rename(part, to))) r = perr(t, "mv", to, r);
        if (r) {
            if (src.type == VT_DIR) rm_tree(part);
            else vfs_remove(part);
        } else {
            r = vfs_sync();
            if (!r) r = src.type == VT_DIR ? rm_tree(a) : vfs_remove(a);
            if (r) r = perr(t, "mv", from, r);
        }
    }
    kfree(buf);
    return r;
}

static int cmd_mv(struct tty *t, int argc, char **argv)
{
    PATH_BUF(dst);
    if (!dst) return perr(t, "mv", argv[1], VE_NOMEM);
    bool noclobber = argc > 1 && !strcmp(argv[1], "-n");               /* -n: never replace an existing file */
    if (noclobber) { argv++; argc--; }
    if (argc < 3) return USAGE;
    const char *target = argv[argc - 1];
    bool into = is_dir(target);
    int rc = 0;
    if (argc > 3 && !into) { cmd_err(t, "mv: target '%s' is not a directory", target); return 1; }
    for (int i = 1; i < argc - 1; i++) {
        int r = into ? target_path(argv[i], target, dst) : strlcpy(dst, target, VPATH_MAX) >= VPATH_MAX ? VE_NAMETOOLONG : 0;
        PATH_BUF(from);
        PATH_BUF(to);
        if (!from || !to) r = VE_NOMEM;
        if (!r) r = sh_path_own(argv[i], from);
        if (!r) r = sh_path(dst, false, to);        /* a link there is replaced */
        if (!r) r = vfs_rename2(from, to, noclobber ? VR_NOREPLACE : 0);
        if (r == VE_XDEV) {
            r = move_across(t, from, to, noclobber);
            if (r) rc = r;
        } else if (r) rc = perr(t, "mv", argv[i], r);
    }
    return rc;
}

/* ln <file> <name>: a second name of the file; ln -s <target> <name>: a symbolic link, its text as given */
static int cmd_ln(struct tty *t, int argc, char **argv)
{
    bool soft = argc > 1 && !strcmp(argv[1], "-s");
    if (soft) { argv++; argc--; }
    if (argc != 3) return USAGE;
    PATH_BUF(from);
    PATH_BUF(to);
    int r = !from || !to ? VE_NOMEM : sh_path(argv[2], false, to);
    if (!r && !soft) r = sh_path_own(argv[1], from);
    if (!r) r = soft ? vfs_symlink(argv[1], to) : vfs_link(from, to);
    return r ? perr(t, "ln", argv[2], r) : 0;
}

static int cmd_df(struct tty *t, int argc, char **argv)
{
    uint32_t bs;
    uint64_t blocks, used;
    tputs(t, "Filesystem     1K-blocks      Used Available Use% Mounted on\n");
    if (!vfs_statfs(&bs, &blocks, &used) && blocks) {
        uint64_t total_k = blocks * (bs / 1024), used_k = used * (bs / 1024);
        tprintf(t, "%-14s %9llu %9llu %9llu %3u%% %s\n", "disk0", (unsigned long long)total_k, (unsigned long long)used_k,
                (unsigned long long)(total_k - used_k), (unsigned)((used * 100 + blocks - 1) / blocks), "/");
    }
    tprintf(t, "%-14s %9u %9u %9u %3s  %s\n", "proc", 0u, 0u, 0u, "-", "/proc");
    tprintf(t, "%-14s %9u %9u %9u %3s  %s\n", "dev", 0u, 0u, 0u, "-", "/dev");
    return 0;
}

/* A number with an optional K, M or G suffix (powers of 1024) */
static uint64_t dd_num(const char *s)
{
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
    return *s == 'K' || *s == 'k' ? v << 10 : *s == 'M' || *s == 'm' ? v << 20 : *s == 'G' || *s == 'g' ? v << 30 : v;
}

/* dd if=<file> of=<file> [bs=N] [count=N] [skip=N] [seek=N]: copy count blocks of bs bytes; skip blocks of the
 * input and seek blocks of the output first. With seek= the output is not truncated. */
static int cmd_dd(struct tty *t, int argc, char **argv)
{
    const char *in_path = NULL, *out_path = NULL;
    uint64_t bs = 512, count = ~0ull, skip = 0, seek = 0, total = 0;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "if=", 3)) in_path = argv[i] + 3;
        else if (!strncmp(argv[i], "of=", 3)) out_path = argv[i] + 3;
        else if (!strncmp(argv[i], "bs=", 3)) bs = dd_num(argv[i] + 3);
        else if (!strncmp(argv[i], "count=", 6)) count = dd_num(argv[i] + 6);
        else if (!strncmp(argv[i], "skip=", 5)) skip = dd_num(argv[i] + 5);
        else if (!strncmp(argv[i], "seek=", 5)) seek = dd_num(argv[i] + 5);
        else return USAGE;
    }
    if (!in_path || !out_path || !bs || bs > (1u << 20)) return USAGE;
    char *buf = kmalloc((size_t)bs);
    if (!buf) return perr(t, "dd", "", VE_NOMEM);
    int in = sh_open(in_path, VO_READ), out = -1, r = 0;
    if (in < 0) r = perr(t, "dd", in_path, in);
    if (!r && (out = sh_open(out_path, VO_WRITE | VO_CREAT | (seek ? 0 : VO_TRUNC))) < 0) r = perr(t, "dd", out_path, out);
    int64_t p;
    if (!r && skip && (p = vfs_seek(in, (int64_t)(skip * bs), VS_SET)) < 0) r = perr(t, "dd", in_path, (int)p);
    if (!r && seek && (p = vfs_seek(out, (int64_t)(seek * bs), VS_SET)) < 0) r = perr(t, "dd", out_path, (int)p);
    for (uint64_t i = 0; !r && i < count; i++) {
        int n = vfs_read(in, buf, (uint32_t)bs);
        if (n <= 0) { if (n < 0) r = perr(t, "dd", in_path, n); break; }
        int w = vfs_write(out, buf, (uint32_t)n);
        if (w != n) { r = perr(t, "dd", out_path, w < 0 ? w : VE_NOSPC); break; }
        total += (uint64_t)n;
    }
    kfree(buf);
    if (in >= 0) vfs_close(in);
    if (out >= 0) { int c = vfs_close(out); if (c && !r) r = perr(t, "dd", out_path, c); }
    tprintf(t, "%llu bytes copied\n", (unsigned long long)total);
    return r ? -1 : 0;
}

static int cmd_sync(struct tty *t, int argc, char **argv)
{
    proc_writeback_all(0);
    int r = vfs_sync();
    if (r) tprintf(t, "sync: %s\n", vfs_strerror(r));
    return r ? 1 : 0;
}

static int cmd_mkfs(struct tty *t, int argc, char **argv)
{
    bool lose = argc == 3 && !strcmp(argv[2], "--lose-volume");
    if ((argc != 2 && !lose) || strcmp(argv[1], "--erase-disk")) {
        tputs(t, "usage: mkfs --erase-disk [--lose-volume]\n"
                 "Erases the whole disk and makes an empty file system on it. Only for a disk that was not\n"
                 "mounted at boot because it holds something else; a mounted file system is never erased.\n"
                 "--lose-volume: also if it holds a file system that is recognised.\n");
        return 1;
    }
    char found[96];
    int r = vfs_format_disk(lose, found, sizeof(found));
    if (r == VE_EXIST) tputs(t, "mkfs: a file system is mounted on /; it is not erased\n");
    else if (r == VE_NOTEMPTY)
        tprintf(t, "mkfs: nothing was erased. The disk holds %s.\n"
                   "Erasing it loses every file on it, for good. If that is what you want:\n"
                   "    mkfs --erase-disk --lose-volume\n", found);
    else if (r) tprintf(t, "mkfs: %s\n", vfs_strerror(r));
    return r ? 1 : 0;
}

static int cmd_mount(struct tty *t, int argc, char **argv)
{
    uint32_t block_size;
    uint64_t blocks, used;
    if (!vfs_statfs(&block_size, &blocks, &used)) tprintf(t, "disk0 on / type %s (rw)\n", vfs_fsname());
    tputs(t, "proc on /proc type proc (ro)\ndev on /dev type devfs (rw)\n");
    return 0;
}

static int cmd_stat(struct tty *t, int argc, char **argv)
{
    if (argc < 2) return USAGE;
    for (int i = 1; i < argc; i++) {
        PATH_BUF(abs);
        if (!abs) return perr(t, "stat", argv[i], VE_NOMEM);
        struct vstat st;
        int r = sh_path(argv[i], false, abs);
        if (!r) r = vfs_stat(abs, &st);
        if (r) return perr(t, "stat", argv[i], r);
        char mode[11], owner[USER_NAME_MAX];
        mode_string(st.type, st.mode, mode);
        strlcpy(owner, owner_name(st.uid), sizeof(owner));
        tprintf(t, "  File: %s", abs);
        if (st.type == VT_LINK) {
            PATH_BUF(target);
            tprintf(t, " -> %s", target ? link_target(abs, NULL, target, VPATH_MAX) : "?");
        }
        tprintf(t, "\n  Size: %llu\tType: %s\n", (unsigned long long)st.size,
                st.type == VT_DIR ? "directory" : st.type == VT_DEV ? "character device"
                : st.type == VT_LINK ? "symbolic link" : st.type == VT_FIFO ? "fifo" : st.type == VT_SOCK ? "socket" : "regular file");
        tprintf(t, "Access: (%04o/%s)  Uid: (%u/%s)  Gid: (%u/%s)\n", (unsigned)st.mode, mode,
                (unsigned)st.uid, owner, (unsigned)st.gid, owner_name(st.gid));
        const struct { const char *label; int64_t t; } times[] = { { "Access", st.atime }, { "Modify", st.mtime }, { "Change", st.ctime } };
        for (int k = 0; k < 3; k++) {                   /* UTC; "-" when the time is not known */
            struct datetime d;
            if (times[k].t <= 0) { tprintf(t, "%s: -\n", times[k].label); continue; }
            time_to_date((uint32_t)times[k].t, &d);
            tprintf(t, "%s: %04u-%02u-%02u %02u:%02u:%02u UTC\n", times[k].label, d.year, d.month, d.day, d.hour, d.minute, d.second);
        }
    }
    return 0;
}

int cmd_vi(struct tty *t, int argc, char **argv);    /* vi.c */

const struct cmd fs_cmds[] = {
    { "pwd",     "",                  "print the working directory", cmd_pwd, 0 },
    { "cd",      "[dir]",             "change directory", cmd_cd, 0 },
    { "ls",      "[-la] [path...]",   "list directory contents", cmd_ls, 0 },
    { "cat",     "[file...]",         "print files; without a file, read the input or the terminal (Ctrl-D ends)", cmd_cat, 0 },
    { "touch",   "<file...>",         "create empty files", cmd_touch, 0 },
    { "mkdir",   "[-p] [-m mode] <dir...>", "create directories", cmd_mkdir, 0 },
    { "rmdir",   "<dir...>",          "remove empty directories", cmd_rmdir, 0 },
    { "rm",      "[-rf] <path...>",   "remove files or directories", cmd_rm, 0 },
    { "cp",      "[-rn] <src...> <dst>", "copy files (-r: and directories, -n: do not replace)", cmd_cp, 0 },
    { "mv",      "[-n] <src...> <dst>", "move or rename (-n: do not replace)", cmd_mv, 0 },
    { "ln",      "[-s] <target> <name>", "a second name of a file (-s: a symbolic link to the target text)", cmd_ln, 0 },
    { "stat",    "<path...>",         "file status", cmd_stat, 0 },
    { "df",      "",                  "filesystem usage", cmd_df, 0 },
    { "dd",      "if=<f> of=<f> [bs=N] [count=N] [skip=N] [seek=N]", "copy blocks between files (N may end in K, M, G)", cmd_dd, 0 },
    { "sync",    "",                  "write everything to the disk", cmd_sync, 0 },
    { "mkfs",    "--erase-disk [--lose-volume]", "erase a disk that was not mounted and make a file system", cmd_mkfs, CMD_ROOT },
    { "mount",   "",                  "list mounted filesystems", cmd_mount, 0 },
    { "vi",      "<file>",            "edit a file", cmd_vi, 0 },
    { NULL, NULL, NULL, NULL, 0 }
};
