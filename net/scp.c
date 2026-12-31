/* scp server: copies files between a computer and MeoOS over an SSH exec channel.
 *
 * This is the classic rcp protocol, which OpenSSH still speaks with "scp -O" (its default is SFTP now).
 * The client starts "scp -t <path>" on the device to upload ("to") or "scp -f <path>" to download
 * ("from"). The side that sends walks its files and writes one record per item:
 *     C<mode> <size> <name>\n   a file, followed by <size> bytes and one status byte
 *     D<mode> 0 <name>\n        enter a directory (only with -r)
 *     E\n                       leave it
 *     T<mtime> 0 <atime> 0\n    times of the next item (only with -p; MeoOS keeps no file times)
 * and the receiver answers each record, and each file body, with one byte: 0 = ok, 1 = error,
 * 2 = fatal error, the last two followed by a line of text.
 *
 * Everything here runs in the session's task, which already has the uid and gid of the user who
 * logged in, so the VFS applies that user's permissions to every open, mkdir and rename.
 *
 * An upload is written to a temporary name in the target directory and renamed over the final name
 * once it is complete, so an interrupted transfer never leaves a half-written file under that name. */
#include "scp.h"
#include "vfs.h"

#define SCP_BUF     (64 * 1024)     /* file data moves in pieces of this size: a file system write per piece, and one
                                     * of 1 KB costs about as much as one of 64 KB (0.5 MB/s on a USB stick) */
#define SCP_LINE    (VNAME_MAX + 40)
#define SCP_DEPTH   8               /* directory levels with -r; each level of a download holds one fd */
#define SCP_ARGS    8

struct scp {
    struct tty *t;
    bool recursive, preserve;
    bool fatal;                     /* the peer is gone or the protocol is out of step: stop */
    int  errors;
    char path[VPATH_MAX];           /* the item being worked on; grows and shrinks while walking directories */
    char tmp[VPATH_MAX];
    struct vdirent de;              /* one for every level: kept off the stack */
    char line[SCP_LINE];
    uint8_t buf[SCP_BUF];
};

/* ---- protocol bytes ---- */
static void wr(struct scp *sc, const void *p, int n) { sc->t->write(sc->t, p, n); }
static void ack(struct scp *sc) { wr(sc, "", 1); }

/* Report an error to the peer; it prints the text and goes on with the next item */
static void fail(struct scp *sc, const char *what, const char *why)
{
    int n = ksnprintf(sc->line, sizeof(sc->line), "%cscp: %s: %s\n", 1, what, why);
    if (n >= (int)sizeof(sc->line)) { n = (int)sizeof(sc->line) - 1; sc->line[n - 1] = '\n'; }
    wr(sc, sc->line, n);
    sc->errors++;
}
static void fail_err(struct scp *sc, const char *what, int err) { fail(sc, what, vfs_strerror(err)); }

static int rd(struct scp *sc)
{
    int c = sc->fatal ? -1 : tty_getc(sc->t);
    if (c < 0) sc->fatal = true;
    return c;
}

/* The peer's answer to something we sent. true = go on with this item. */
static bool response(struct scp *sc)
{
    int c = rd(sc);
    if (c == 0) return true;
    if (c < 0) return false;
    sc->errors++;
    if (c != 1) sc->fatal = true;           /* 2 = fatal; anything else: out of step */
    for (int i = 0; i < 512 && c != '\n' && c >= 0; i++) c = rd(sc);   /* the text went to the user already */
    return false;
}

/* ---- paths ---- */
static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Append "/name" to sc->path. Returns the old length (to cut it off again) or -1 if it does not fit. */
static int path_push(struct scp *sc, const char *name)
{
    int len = (int)strlen(sc->path), add = (int)strlen(name);
    bool root = len == 1 && sc->path[0] == '/';
    if (len + 1 + add >= VPATH_MAX) return -1;
    ksnprintf(sc->path + (root ? 0 : len), (size_t)(VPATH_MAX - len), "/%s", name);
    return len;
}

static bool is_dir(const char *path)
{
    struct vstat st;
    return !vfs_stat(path, &st) && st.type == VT_DIR;
}

/* ---- download: device -> computer ---- */
static void source(struct scp *sc, int depth)
{
    struct vstat st;
    const char *name = base_name(sc->path);
    int r = vfs_stat(sc->path, &st);
    if (r) { fail_err(sc, sc->path, r); return; }
    if (!*name) { fail(sc, sc->path, "cannot copy the root directory itself"); return; }

    if (st.type == VT_DIR) {
        if (!sc->recursive) { fail(sc, sc->path, "not a regular file (use -r for directories)"); return; }
        if (depth >= SCP_DEPTH) { fail(sc, sc->path, "directory nesting too deep"); return; }
        int fd = vfs_opendir(sc->path);
        if (fd < 0) { fail_err(sc, sc->path, fd); return; }
        int n = ksnprintf(sc->line, sizeof(sc->line), "D%04o 0 %s\n", (unsigned)(st.mode & 0777), name);
        wr(sc, sc->line, n);
        if (response(sc)) {
            while (!sc->fatal && vfs_readdir(fd, &sc->de) > 0) {
                int cut = path_push(sc, sc->de.name);
                if (cut < 0) { fail_err(sc, sc->de.name, VE_NAMETOOLONG); continue; }
                source(sc, depth + 1);
                sc->path[cut] = 0;
                if (!cut) strcpy(sc->path, "/");
            }
            if (!sc->fatal) { wr(sc, "E\n", 2); response(sc); }
        }
        vfs_close(fd);
        return;
    }
    if (st.type != VT_FILE) { fail(sc, sc->path, "not a regular file"); return; }

    int fd = vfs_open(sc->path, VO_READ);
    if (fd < 0) { fail_err(sc, sc->path, fd); return; }
    int n = ksnprintf(sc->line, sizeof(sc->line), "C%04o %llu %s\n", (unsigned)(st.mode & 0777), (unsigned long long)st.size, name);
    wr(sc, sc->line, n);
    if (response(sc)) {
        /* The record promised st.size bytes, so exactly that many go out even if the file shrinks or
         * a read fails; the status after the data then tells the client that the copy is bad. */
        uint64_t left = st.size;
        int err = 0;
        while (left) {
            uint32_t want = left < SCP_BUF ? (uint32_t)left : SCP_BUF;
            int got = err ? 0 : vfs_read(fd, sc->buf, want);
            if (got < 0) err = got;
            else if (!err && (uint32_t)got < want) err = VE_IO;
            if (got < 0) got = 0;
            memset(sc->buf + got, 0, want - (uint32_t)got);
            wr(sc, sc->buf, (int)want);
            left -= want;
        }
        if (err) fail(sc, sc->path, err == VE_IO ? "file changed while it was read" : vfs_strerror(err));
        else ack(sc);
        response(sc);
    }
    vfs_close(fd);
}

/* ---- upload: computer -> device ---- */

/* Is there room for a file of this size? Only a first check: the block count ignores what
 * littlefs needs for its own metadata, so a write can still fail later (and is handled there). */
static bool has_room(uint64_t size)
{
    uint32_t bs;
    uint64_t blocks, used;
    if (vfs_statfs(&bs, &blocks, &used)) return true;
    uint64_t free_blocks = blocks > used ? blocks - used : 0;
    return size / bs < free_blocks || (size / bs == free_blocks && size % bs == 0);
}

/* Create the temporary file next to sc->path. Returns the fd or a VE_* error; *in_place tells that
 * the directory is not ours to add files to and the existing file is being overwritten directly. */
static int open_target(struct scp *sc, bool exists, bool *in_place)
{
    struct vstat st;
    *in_place = false;
    strlcpy(sc->tmp, sc->path, VPATH_MAX);
    char *name = (char *)base_name(sc->tmp);
    /* One name per task slot: unique among running transfers, and a leftover from a power cut is
     * reused (truncated) by a later upload instead of piling up. */
    if (ksnprintf(name, (size_t)(sc->tmp + VPATH_MAX - name), ".scp%d.tmp", current_task->id)
            >= (int)(sc->tmp + VPATH_MAX - name)) return VE_NAMETOOLONG;
    vfs_remove(sc->tmp);
    int fd = vfs_open(sc->tmp, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd == VE_ACCES && exists) {
        /* a writable file in a directory we may not change: like Unix, write into it directly */
        sc->tmp[0] = 0;
        *in_place = true;
        return vfs_open(sc->path, VO_WRITE | VO_TRUNC);
    }
    if (fd < 0) return fd;
    /* In a shared directory such as /tmp another user could have planted a file with our temporary
     * name; data written to it would be theirs to read. Only continue with a file we own. */
    if (vfs_stat(sc->tmp, &st) || st.uid != current_task->uid || vfs_chmod(sc->tmp, 0600)) {
        vfs_close(fd);
        return VE_ACCES;
    }
    return fd;
}

/* Receive one file into sc->path */
static void sink_file(struct scp *sc, unsigned mode, uint64_t size)
{
    struct vstat old;
    bool exists = !vfs_stat(sc->path, &old), in_place;
    int fd, err = 0;

    if (exists && old.type != VT_FILE) { fail(sc, sc->path, old.type == VT_DIR ? "Is a directory" : "not a regular file"); return; }
    if (exists) {                           /* replacing a file needs write permission on it, as with cp */
        fd = vfs_open(sc->path, VO_WRITE);
        if (fd < 0) { fail_err(sc, sc->path, fd); return; }
        vfs_close(fd);
    }
    if (!has_room(size)) { fail_err(sc, sc->path, VE_NOSPC); return; }
    fd = open_target(sc, exists, &in_place);
    if (fd < 0) { fail_err(sc, sc->path, fd); return; }

    ack(sc);                                /* the client now sends the contents */
    for (uint64_t left = size; left && !sc->fatal; ) {
        uint32_t want = left < SCP_BUF ? (uint32_t)left : SCP_BUF, got = 0;
        while (got < want && sc->t->read && sc->t->pipe == 1 && !sc->fatal) {   /* a block at once */
            int n = sc->t->read(sc->t, sc->buf + got, (int)(want - got));
            if (n <= 0) { sc->fatal = true; break; }
            got += (uint32_t)n;
        }
        while (got < want) {
            int c = rd(sc);
            if (c < 0) break;
            sc->buf[got++] = (uint8_t)c;
        }
        if (got < want) break;
        if (!err) {                         /* after an error the rest is still read, to stay in step */
            int w = vfs_write(fd, sc->buf, want);
            if (w != (int)want) err = w < 0 ? w : VE_IO;
        }
        left -= want;
        task_yield();                       /* flash writes are slow: let others run (and use the filesystem) between pieces */
    }
    bool sent = response(sc);               /* the client's own verdict on the file */
    int r = vfs_close(fd);
    if (!err) err = r;
    if (sc->fatal || !sent) {               /* interrupted or the client gave up: nothing is kept */
        if (!in_place) vfs_remove(sc->tmp);
        return;
    }
    if (!err && !in_place) {
        /* an existing file keeps its mode (and, when root replaces it, its owner) unless -p asks otherwise */
        uint16_t m = sc->preserve ? (uint16_t)(mode & 0777) : exists ? old.mode : (uint16_t)(mode & 0755);
        err = vfs_chmod(sc->tmp, m);
        if (!err && exists && !current_task->uid) vfs_chown(sc->tmp, old.uid, old.gid);
        if (!err) err = vfs_rename(sc->tmp, sc->path);
    } else if (!err && sc->preserve) {
        vfs_chmod(sc->path, (uint16_t)(mode & 0777));
    }
    if (err) {
        if (!in_place) vfs_remove(sc->tmp);
        fail_err(sc, sc->path, err);
        return;
    }
    ack(sc);
}

/* Read one record into sc->line, without the newline. Returns its length, or -1 at the end of the session. */
static int read_record(struct scp *sc)
{
    int len = 0;
    for (;;) {
        int c = rd(sc);
        if (c < 0) {
            if (!len) sc->fatal = false;    /* end of input between records is the normal end */
            return -1;
        }
        if (c == '\n') break;
        if (len >= SCP_LINE - 1) { sc->fatal = true; return -1; }
        sc->line[len++] = (char)c;
    }
    sc->line[len] = 0;
    return len;
}

/* Parse "<mode> <size> <name>" after the record letter */
static bool parse_record(char *s, unsigned *mode, uint64_t *size, char **name)
{
    unsigned m = 0;
    int digits = 0;
    for (; *s >= '0' && *s <= '7'; s++, digits++) m = m << 3 | (unsigned)(*s - '0');
    if (digits < 3 || digits > 5 || *s++ != ' ') return false;
    char *sp = strchr(s, ' ');
    if (!sp) return false;
    *sp = 0;
    uint64_t v = 0;                         /* a decimal file size: files can be larger than 4 GB */
    if (!*s) return false;
    for (const char *d = s; *d; d++) {
        if (*d < '0' || *d > '9' || v > (UINT64_MAX - 9) / 10) return false;
        v = v * 10 + (uint64_t)(*d - '0');
    }
    *size = v;
    *mode = m;
    *name = sp + 1;
    /* the name must be a single component: never let the client step out of the target directory */
    return **name && !strchr(*name, '/') && strcmp(*name, ".") && strcmp(*name, "..") && strlen(*name) < VNAME_MAX;
}

/* Receive items into sc->path until the end of the session (depth 0) or the directory's E record */
static void sink(struct scp *sc, int depth)
{
    while (!sc->fatal) {
        unsigned mode;
        uint64_t size;
        char *name;
        if (read_record(sc) < 0) {
            if (depth) sc->fatal = true;    /* cut off inside a directory */
            return;
        }
        char kind = sc->line[0];
        if (kind == 1 || kind == 2) {       /* the client reports a problem on its side */
            sc->errors++;
            if (kind == 2) sc->fatal = true;
            continue;
        }
        if (kind == 'T') { ack(sc); continue; }         /* no file times to set */
        if (kind == 'E' && depth) { ack(sc); return; }
        if ((kind != 'C' && kind != 'D') || !parse_record(sc->line + 1, &mode, &size, &name)) {
            fail(sc, "protocol error", "unexpected record");
            sc->fatal = true;
            return;
        }
        /* "scp a host:dir" puts a into the directory, "scp a host:b" names the copy b */
        int cut = -1;
        if (depth || is_dir(sc->path)) {
            cut = path_push(sc, name);
            if (cut < 0) { fail_err(sc, name, VE_NAMETOOLONG); continue; }
        }
        if (kind == 'C') {
            sink_file(sc, mode, size);
        } else if (!sc->recursive) {
            fail(sc, sc->path, "received a directory without -r");
            sc->fatal = true;
        } else if (depth >= SCP_DEPTH) {
            fail(sc, sc->path, "directory nesting too deep");
        } else {
            int r = is_dir(sc->path) ? 0 : vfs_mkdir(sc->path);
            if (!r && sc->preserve) vfs_chmod(sc->path, (uint16_t)(mode & 0777));
            if (r) fail_err(sc, sc->path, r);
            else { ack(sc); sink(sc, depth + 1); }
        }
        if (cut == 0) strcpy(sc->path, "/");
        else if (cut > 0) sc->path[cut] = 0;
    }
}

/* ---- command line ---- */

/* Split in place; '...' and "..." group words and \ takes the next character literally */
static int split_args(char *s, char **argv, int max)
{
    int argc = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s || argc == max) break;
        char *out = argv[argc++] = s, quote = 0;
        for (; *s && (quote || *s != ' '); s++) {
            if (quote && *s == quote) quote = 0;
            else if (!quote && (*s == '\'' || *s == '"')) quote = *s;
            else if (*s == '\\' && quote != '\'' && s[1]) *out++ = *++s;
            else *out++ = *s;
        }
        if (*s) s++;
        *out = 0;
    }
    return argc;
}

/* The task starts in the user's home directory, so "~/x" is simply "x" */
static int resolve_arg(struct scp *sc, const char *arg)
{
    if (arg[0] == '~' && (arg[1] == '/' || !arg[1])) arg = arg[1] && arg[2] ? arg + 2 : ".";
    return vfs_resolve(arg, sc->path);
}

int scp_exec(struct tty *t, char *line)
{
    char *argv[SCP_ARGS];
    bool to = false, from = false, need_dir = false, bad = false;
    int argc = split_args(line, argv, SCP_ARGS), first = 1, status = 1;
    struct scp *sc = kmalloc(sizeof(*sc));
    if (!sc) { tputs(t, "\001scp: out of memory\n"); return 1; }
    memset(sc, 0, sizeof(*sc));
    sc->t = t;

    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        if (!strcmp(argv[first], "--")) { first++; break; }
        for (const char *o = argv[first] + 1; *o; o++) {
            switch (*o) {
            case 't': to = true; break;
            case 'f': from = true; break;
            case 'r': sc->recursive = true; break;
            case 'p': sc->preserve = true; break;
            case 'd': need_dir = true; break;
            case 'v': case 'q': break;
            default:  bad = true;
            }
        }
    }
    int paths = argc - first;
    if (bad || to == from || paths < 1 || (to && paths != 1)) {
        tputs(t, "\001scp: this is the server side of scp; run on your computer: scp -O <file> <user>@<host>:<path>\n");
        goto out;
    }

    if (to) {
        int r = resolve_arg(sc, argv[first]);
        if (r) { fail_err(sc, argv[first], r); goto out; }
        if (need_dir && !is_dir(sc->path)) { fail_err(sc, sc->path, VE_NOTDIR); goto out; }
        ack(sc);
        sink(sc, 0);
    } else if (response(sc)) {              /* the client says when it is ready */
        for (int i = first; i < argc && !sc->fatal; i++) {
            int r = resolve_arg(sc, argv[i]);
            if (r) fail_err(sc, argv[i], r);
            else source(sc, 0);
        }
    }
    status = sc->errors || sc->fatal ? 1 : 0;
out:
    kfree(sc);
    return status;
}
