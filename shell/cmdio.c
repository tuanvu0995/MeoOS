/* Helpers shared by the shell commands (see cmdio.h) */
#include "cmdio.h"

/* ---- messages ---- */
/* A message is one write where it fits: a longer one (a long path) goes out in pieces, never cut */
struct ebuf { struct tty *t; char buf[160]; int n; };
static void ebuf_put(void *ctx, char c)
{
    struct ebuf *b = ctx;
    if (b->n == (int)sizeof(b->buf)) { b->t->write(b->t, b->buf, b->n); b->n = 0; }
    b->buf[b->n++] = c;
}

void cmd_err(struct tty *t, const char *fmt, ...)
{
    struct ebuf b;
    b.t = tty_err(t);
    b.n = 0;
    va_list ap;
    va_start(ap, fmt);
    kvfmt(ebuf_put, &b, fmt, ap);
    va_end(ap);
    ebuf_put(&b, '\n');
    b.t->write(b.t, b.buf, b.n);
}

int cmd_perr(struct tty *t, const char *cmd, const char *path, int err)
{
    cmd_err(t, "%s: %s: %s", cmd, path, vfs_strerror(err));
    return 1;
}

/* ---- options ---- */
int cmd_getopt(struct tty *t, int argc, char **argv, const char *spec, uint32_t *flags, const char **vals)
{
    int i = 1;
    *flags = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) return i + 1;
        for (const char *f = argv[i] + 1; *f; f++) {
            int bit = 0;
            const char *s = spec;
            for (; *s && *s != *f; s++) if (*s != ':') bit++;
            if (!*s || *f == ':') { cmd_err(t, "%s: invalid option -- '%c'", argv[0], *f); return -1; }
            *flags |= 1u << bit;
            if (s[1] != ':') continue;
            if (f[1]) vals[bit] = f + 1;
            else if (i + 1 < argc) vals[bit] = argv[++i];
            else { cmd_err(t, "%s: option requires an argument -- '%c'", argv[0], *f); return -1; }
            break;
        }
    }
    return i;
}

/* ---- byte search: a machine word at a time ---- */
typedef uintptr_t __attribute__((may_alias)) cword_t;
#define ONES  ((cword_t)-1 / 0xFF)
#define HIGHS (ONES * 0x80)

void *cmd_memchr(const void *s, int c, size_t n)
{
    const uint8_t *p = s;
    uint8_t ch = (uint8_t)c;
    for (; n && ((uintptr_t)p & (sizeof(cword_t) - 1)); p++, n--)
        if (*p == ch) return (void *)p;
    const cword_t *w = (const cword_t *)p;
    cword_t rep = ONES * ch;
    for (; n >= sizeof(cword_t); w++, n -= sizeof(cword_t)) {
        cword_t x = *w ^ rep;
        if ((x - ONES) & ~x & HIGHS) break;             /* some byte of the word is c */
    }
    for (p = (const uint8_t *)w; n; p++, n--)
        if (*p == ch) return (void *)p;
    return NULL;
}

/* A command that runs in the shell's own task has to look for Ctrl-C itself (a pipeline is watched by the shell) */
bool cmd_interrupted(struct tty *t)
{
    struct tty *term = t->term ? t->term : t;
    if (term->pipe || (current_task->flags & TF_BG) || !term->avail) return false;
    while (term->avail(term) > 0) {
        int c = tty_getc(term);
        if (c == 0x03 || c < 0) { tputs(term, "^C\n"); return true; }
    }
    return false;
}

/* ---- input ---- */
/* Standard input of the text tools: the data a pipeline or "< file" delivers. Returns 0 at its end. */
int shell_stdin_read(struct tty *t, void *buf, int n)
{
    if (t->read) return t->read(t, buf, n);
    char *b = buf;
    int c = tty_getc(t), i = 0;
    if (c < 0) return 0;
    b[i++] = (char)c;
    while (i < n && t->avail && t->avail(t) > 0 && (c = tty_getc(t)) >= 0) b[i++] = (char)c;
    return i;
}

int cin_open(struct cin *in, struct tty *t, const char *cmd, const char *path)
{
    memset(in, 0, sizeof(*in));
    in->t = t;
    in->fd = -1;
    if (path && strcmp(path, "-")) {
        struct vstat st;
        int r = sh_stat(path, &st);
        if (!r && st.type == VT_DIR) r = VE_ISDIR;
        if (!r) { in->fd = sh_open(path, VO_READ); r = in->fd < 0 ? in->fd : 0; }
        if (r) { in->fd = -1; cmd_perr(t, cmd, path, r); return -1; }
    } else if (!t->pipe) {
        cmd_err(t, "%s: no input: name a file, or use a pipe or '< file'", cmd);
        return -1;
    }
    in->cap = CMD_IOBUF;
    in->buf = kmalloc((size_t)in->cap + 1);
    if (!in->buf) {
        if (in->fd >= 0) vfs_close(in->fd);
        in->fd = -1;
        cmd_err(t, "%s: out of memory", cmd);
        return -1;
    }
    in->own = true;
    return 0;
}

int cin_read(struct cin *in, void *buf, int n)
{
    if (in->eof) return 0;
    int r = in->fd >= 0 ? vfs_read(in->fd, buf, (uint32_t)n) : shell_stdin_read(in->t, buf, n);
    if (r <= 0) { in->eof = true; return 0; }
    return r;
}

int cin_fill(struct cin *in)
{
    int left = in->n - in->pos;
    if (in->pos && left) memmove(in->buf, in->buf + in->pos, (size_t)left);
    in->pos = 0;
    in->n = left;
    if (in->n < in->cap) {
        if (cmd_interrupted(in->t)) { in->intr = in->eof = true; in->n = 0; return 0; }
        in->n += cin_read(in, in->buf + in->n, in->cap - in->n);
    }
    return in->n;
}

char *cin_line(struct cin *in, int *len)
{
    for (;;) {
        char *s = in->buf + in->pos;
        int avail = in->n - in->pos;
        char *nl = avail ? cmd_memchr(s, '\n', (size_t)avail) : NULL;
        in->partial = false;
        if (nl) {
            *nl = 0;
            *len = (int)(nl - s);
            in->pos += *len + 1;
            return s;
        }
        if (in->eof || avail == in->cap) {              /* the last line, or one longer than the buffer */
            if (!avail) return NULL;
            in->partial = !in->eof;
            s[avail] = 0;
            *len = avail;
            in->pos = in->n;
            return s;
        }
        cin_fill(in);
    }
}

void cin_close(struct cin *in)
{
    if (in->fd >= 0) vfs_close(in->fd);
    if (in->own) kfree(in->buf);
    in->fd = -1;
    in->buf = NULL;
    in->own = false;
}

/* ---- output ---- */
void cout_open(struct cout *o, struct tty *t)
{
    o->t = t;
    o->n = 0;
    o->dead = false;
    o->buf = kmalloc(CMD_IOBUF);
    o->cap = o->buf ? CMD_IOBUF : 0;                    /* without memory, every write goes straight out */
}

void cout_flush(struct cout *o)
{
    if (o->n && !o->dead) o->t->write(o->t, o->buf, o->n);
    o->n = 0;
    if ((o->t->gone && *o->t->gone) || cmd_interrupted(o->t)) o->dead = true;
}

void cout_write(struct cout *o, const char *s, int n)
{
    if (o->dead) return;
    if (n >= o->cap) {                                  /* big: no point in copying it */
        cout_flush(o);
        if (!o->dead) o->t->write(o->t, s, n);
        return;
    }
    if (o->n + n > o->cap) cout_flush(o);
    memcpy(o->buf + o->n, s, (size_t)n);
    o->n += n;
}

void cout_puts(struct cout *o, const char *s) { cout_write(o, s, (int)strlen(s)); }

static void cout_fmt_put(void *ctx, char c) { cout_putc(ctx, c); }

void cout_printf(struct cout *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvfmt(cout_fmt_put, o, fmt, ap);
    va_end(ap);
}

void cout_close(struct cout *o)
{
    cout_flush(o);
    kfree(o->buf);
    o->buf = NULL;
    o->cap = 0;
}

/* ---- small things ---- */
const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

bool cmd_parse_long(const char *s, long *out)
{
    bool neg = *s == '-';
    if (neg || *s == '+') s++;
    if (!*s) return false;
    long v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10 + (*s - '0');
    }
    *out = neg ? -v : v;
    return true;
}
