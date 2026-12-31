/* Text tools: echo printf head tail wc sort uniq cut tr tee seq yes basename dirname hexdump xxd.
 * They read a block at a time (struct cin), find line ends with a word-wide scan and write through a
 * buffer (struct cout): no allocation per line, and memory use that does not grow with the input
 * (except sort, which has to hold all of it). */
#include "cmdio.h"
#include "pathbuf.h"

/* Run fn over every input: the operands from index first on, or standard input when there is none */
#define EACH_INPUT(i, first, argc) for (int i = (first); i < (argc) || i == (first); i++)

static const char *input_name(int i, int argc, char **argv) { return i < argc ? argv[i] : NULL; }

/* ---- echo, printf ---- */
/* Decode one backslash escape at *pp (which points just after the backslash). Returns the byte, -1 for \c */
static int escape(const char **pp)
{
    const char *p = *pp;
    int c = (uint8_t)*p++, v = 0;
    switch (c) {
    case 'n': c = '\n'; break;
    case 't': c = '\t'; break;
    case 'r': c = '\r'; break;
    case 'a': c = 7; break;
    case 'b': c = 8; break;
    case 'e': c = 27; break;
    case 'f': c = 12; break;
    case 'v': c = 11; break;
    case 'c': c = -1; break;
    case '0':
        for (int k = 0; k < 3 && *p >= '0' && *p <= '7'; k++) v = v * 8 + (*p++ - '0');
        c = v & 255;
        break;
    case 'x':
        for (int k = 0; k < 2; k++) {
            int d = *p >= '0' && *p <= '9' ? *p - '0' : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : -1;
            if (d < 0) break;
            v = v * 16 + d;
            p++;
        }
        c = v;
        break;
    case 0: c = '\\'; p--; break;
    default: break;                         /* \\ and anything else: the character itself */
    }
    *pp = p;
    return c;
}

/* Returns false after \c (stop all output) */
static bool put_escaped(struct cout *o, const char *s)
{
    while (*s) {
        if (*s != '\\') { cout_putc(o, *s++); continue; }
        s++;
        int c = escape(&s);
        if (c < 0) return false;
        cout_putc(o, (char)c);
    }
    return true;
}

static int cmd_echo(struct tty *t, int argc, char **argv)
{
    int first = 1;
    bool newline = true, esc = false;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        const char *f = argv[first] + 1;
        if (f[strspn(f, "neE")]) break;         /* not an option: print it */
        for (; *f; f++) {
            if (*f == 'n') newline = false;
            else esc = *f == 'e';
        }
    }
    struct cout o;
    cout_open(&o, t);
    for (int i = first; i < argc; i++) {
        if (!esc) cout_puts(&o, argv[i]);
        else if (!put_escaped(&o, argv[i])) { newline = false; break; }
        if (i + 1 < argc) cout_putc(&o, ' ');
    }
    if (newline) cout_putc(&o, '\n');
    cout_close(&o);
    return 0;
}

/* printf FORMAT [ARG...]: %s %c %d %i %u %x %X %o %b %% with flags and width; the format is reused
 * while arguments remain, as in POSIX */
static int cmd_printf(struct tty *t, int argc, char **argv)
{
    if (argc < 2) return USAGE;
    struct cout o;
    int arg = 2, rc = 0;
    cout_open(&o, t);
    do {
        int used = arg;
        for (const char *f = argv[1]; *f; ) {
            if (*f == '\\') {
                f++;
                int c = escape(&f);
                if (c < 0) goto out;
                cout_putc(&o, (char)c);
            } else if (*f != '%') {
                cout_putc(&o, *f++);
            } else if (f[1] == '%') {
                cout_putc(&o, '%');
                f += 2;
            } else {
                char spec[16];
                int n = 0;
                spec[n++] = *f++;
                while (*f && strchr("-0123456789", *f) && n < 12) spec[n++] = *f++;
                char conv = *f ? *f++ : 0;
                const char *a = arg < argc ? argv[arg++] : "";
                if (conv == 's' || conv == 'c') {
                    spec[n++] = 's'; spec[n] = 0;
                    char one[2] = { a[0], 0 };
                    cout_printf(&o, spec, conv == 'c' ? one : a);
                } else if (conv == 'b') {
                    if (!put_escaped(&o, a)) goto out;
                } else if (conv && strchr("diuxXo", conv)) {
                    long v = 0;
                    if (*a && !cmd_parse_long(a, &v)) {
                        uint32_t u;
                        if (parse_u32(a, &u)) v = (long)u;              /* 0x... */
                        else { cmd_err(t, "printf: %s: invalid number", a); rc = 1; }
                    }
                    spec[n++] = conv == 'i' ? 'd' : conv; spec[n] = 0;
                    cout_printf(&o, spec, (int)v);
                } else {
                    cmd_err(t, "printf: %%%c: invalid conversion", conv ? conv : ' ');
                    rc = 1;
                    goto out;
                }
            }
        }
        if (arg == used) break;                 /* the format takes no arguments: once is enough */
    } while (arg < argc);
out:
    cout_close(&o);
    return rc;
}

/* ---- head ---- */
/* "-n N", "-N" and "-c N" for head and tail. Returns the index of the first operand or -1. */
static int count_args(struct tty *t, int argc, char **argv, uint32_t *n, bool *bytes)
{
    int i = 1;
    *n = 10;
    *bytes = false;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *a = argv[i] + 1, *val;
        if (!strcmp(a, "-")) return i + 1;
        if (*a >= '0' && *a <= '9') { val = a; }
        else if (*a == 'n' || *a == 'c') {
            *bytes = *a == 'c';
            val = a[1] ? a + 1 : i + 1 < argc ? argv[++i] : "";
        } else { cmd_err(t, "%s: invalid option -- '%c'", argv[0], *a); return -1; }
        if (*val == '+') val++;
        if (!parse_u32(val, n)) { cmd_err(t, "%s: invalid number: '%s'", argv[0], val); return -1; }
    }
    return i;
}

static int cmd_head(struct tty *t, int argc, char **argv)
{
    uint32_t n;
    bool bytes;
    int first = count_args(t, argc, argv, &n, &bytes), rc = 0;
    if (first < 0) return USAGE;
    struct cin in;
    struct cout o;
    cout_open(&o, t);
    EACH_INPUT(i, first, argc) {
        const char *path = input_name(i, argc, argv);
        if (cin_open(&in, t, "head", path)) { rc = 1; continue; }
        if (argc - first > 1) cout_printf(&o, "%s==> %s <==\n", i > first ? "\n" : "", path);
        if (bytes) {
            for (uint32_t left = n; left && !o.dead; ) {
                int r = cin_read(&in, in.buf, left < (uint32_t)in.cap ? (int)left : in.cap);
                if (r <= 0) break;
                cout_write(&o, in.buf, r);
                left -= (uint32_t)r;
            }
        } else {
            char *s;
            int len;
            for (uint32_t k = 0; k < n && !o.dead && (s = cin_line(&in, &len)); ) {
                cout_write(&o, s, len);
                if (!in.partial) { cout_putc(&o, '\n'); k++; }
            }
        }
        if (in.intr) rc = ST_INTR;
        cin_close(&in);
    }
    cout_close(&o);
    return rc;
}

/* ---- tail ---- */
/* One pass with a window of the last bytes: no seeking, constant memory. The last n lines (or bytes) are
 * found in the window of 1 to 2 I/O blocks. When they start before it, tail prints what the window holds,
 * says so on the error stream and returns 1: never a silent cut. */
static int tail_one(struct tty *t, struct cout *o, const char *path, uint32_t n, bool bytes)
{
    struct cin in;
    if (cin_open(&in, t, "tail", path)) return 1;
    int win = in.cap, cap = 2 * win, len = 0, r;
    bool dropped = false, cut = false;          /* older input left the window; the request reaches back into it */
    char *buf = kmalloc((size_t)cap);
    if (!buf) { cin_close(&in); cmd_err(t, "tail: out of memory"); return 1; }
    for (;;) {
        if (len == cap) {                       /* full: keep the newer half */
            memcpy(buf, buf + cap - win, (size_t)win);
            len = win;
            dropped = true;
        }
        if (cmd_interrupted(t)) { in.intr = true; break; }
        r = cin_read(&in, buf + len, cap - len);
        if (r <= 0) break;
        len += r;
    }
    int start = len;
    if (bytes) {
        start = (uint32_t)len > n ? len - (int)n : 0;
        cut = dropped && (uint32_t)len < n;
    } else if (n) {
        uint32_t lines = 0;
        if (len && buf[len - 1] == '\n') start--;
        while (start > 0) {
            if (buf[start - 1] == '\n' && ++lines == n) break;
            start--;
        }
        cut = dropped && start == 0;
    }
    if (!in.intr) cout_write(o, buf + start, len - start);
    if (cut && !in.intr) cmd_err(t, "tail: %s: only the last %d bytes are kept; the output starts later than asked", path ? path : "input", len);
    r = in.intr ? ST_INTR : cut ? 1 : 0;
    kfree(buf);
    cin_close(&in);
    return r;
}

/* "tail -n +N": everything from line N on */
static int tail_from(struct tty *t, struct cout *o, const char *path, uint32_t n)
{
    struct cin in;
    if (cin_open(&in, t, "tail", path)) return 1;
    char *s;
    int len;
    uint32_t line = 1;
    while (!o->dead && (s = cin_line(&in, &len))) {
        if (line >= n) {
            cout_write(o, s, len);
            if (!in.partial) cout_putc(o, '\n');
        }
        if (!in.partial) line++;
    }
    int rc = in.intr ? ST_INTR : 0;
    cin_close(&in);
    return rc;
}

/* "tail -f": what is added to the file from now on, until Ctrl-C or nobody reads it */
static int tail_follow(struct tty *t, const char *path)
{
    struct vstat st;
    int fd = sh_open(path, VO_READ);
    if (fd < 0) return cmd_perr(t, "tail", path, fd);
    char *buf = kmalloc(CMD_IOBUF);
    if (!buf) { vfs_close(fd); cmd_err(t, "tail: out of memory"); return 1; }
    uint64_t at = vfs_fstat(fd, &st) ? 0 : st.size;
    while (!cmd_interrupted(t) && !(t->gone && *t->gone)) {
        if (!vfs_fstat(fd, &st) && st.size < at) {
            cmd_err(t, "tail: %s: file truncated", path);
            at = 0;
        }
        vfs_seek(fd, (int64_t)at, VS_SET);
        int r = vfs_read(fd, buf, CMD_IOBUF);
        if (r > 0) { t->write(t, buf, r); at += (uint64_t)r; }
        else task_sleep(200);
    }
    kfree(buf);
    vfs_close(fd);
    return ST_INTR;
}

static int cmd_tail(struct tty *t, int argc, char **argv)
{
    uint32_t n;
    bool bytes, follow = false, from = false;
    char *args[16];
    int na = 0;
    /* -f and a "+N" count are taken out; the rest is as for head */
    for (int i = 0; i < argc && na < 16; i++) {
        if (i && !strcmp(argv[i], "-f")) { follow = true; continue; }
        if (i && ((!strcmp(argv[i - 1], "-n") && argv[i][0] == '+') || !strncmp(argv[i], "-n+", 3))) from = true;
        args[na++] = argv[i];
    }
    if (na == 16) return USAGE;
    int first = count_args(t, na, args, &n, &bytes), rc = 0;
    if (first < 0) return USAGE;
    struct cout o;
    cout_open(&o, t);
    EACH_INPUT(i, first, na) {
        const char *path = input_name(i, na, args);
        if (na - first > 1) cout_printf(&o, "%s==> %s <==\n", i > first ? "\n" : "", path);
        int r = from && !bytes ? tail_from(t, &o, path, n) : tail_one(t, &o, path, n, bytes);
        if (r) rc = r;
    }
    cout_close(&o);
    if (follow && !rc && first == na - 1 && strcmp(args[first], "-")) rc = tail_follow(t, args[first]);
    return rc;
}

/* ---- wc ---- */
static int cmd_wc(struct tty *t, int argc, char **argv)
{
    enum { L = 1, W = 2, C = 4 };
    uint32_t fl;
    int first = cmd_getopt(t, argc, argv, "lwc", &fl, NULL), rc = 0;
    if (first < 0) return USAGE;
    uint64_t tl = 0, tw = 0, tc = 0;
    struct cin in;
    EACH_INPUT(i, first, argc) {
        const char *path = input_name(i, argc, argv);
        uint64_t lines = 0, words = 0, bytes = 0;
        struct vstat st;
        if (fl == C && path && strcmp(path, "-") && !sh_stat(path, &st) && st.type == VT_FILE) {
            bytes = st.size;                    /* only the size is asked: no need to read the file */
        } else {
            if (cin_open(&in, t, "wc", path)) { rc = 1; continue; }
            bool in_word = false;
            int n;
            while ((n = cin_fill(&in)) > 0) {
                const uint8_t *p = (const uint8_t *)in.buf, *e = p + n;
                bytes += (uint64_t)n;
                if (fl == L || fl == (L | C)) {     /* lines only: jump from newline to newline */
                    while (p < e && (p = cmd_memchr(p, '\n', (size_t)(e - p)))) { lines++; p++; }
                } else {
                    for (; p < e; p++) {
                        uint8_t c = *p;
                        bool space = c == ' ' || (c >= 9 && c <= 13);
                        lines += c == '\n';
                        words += !space & !in_word;
                        in_word = !space;
                    }
                }
                in.pos = in.n;
            }
            if (in.intr) rc = ST_INTR;
            cin_close(&in);
        }
        tl += lines; tw += words; tc += bytes;
        for (int pass = 0; pass < 2; pass++) {  /* this file, then after the last one the total */
            uint64_t v[3] = { pass ? tl : lines, pass ? tw : words, pass ? tc : bytes };
            if (pass && !(i + 1 >= argc && argc - first > 1)) break;
            const char *sep = "";
            for (int k = 0; k < 3; k++) {
                if (fl && !(fl & (1u << k))) continue;
                tprintf(t, fl && !(fl & (fl - 1)) ? "%s%u" : "%s%7u", sep, (unsigned)v[k]);
                sep = " ";
            }
            if (pass) tputs(t, " total");
            else if (path) tprintf(t, " %s", path);
            tputs(t, "\n");
        }
    }
    return rc;
}

/* ---- sort ---- */
/* The whole input is held in one block and the lines are sorted through an array of 32-bit offsets with a
 * bottom-up merge sort (stable, O(n log n), short runs made by insertion sort). Memory: the input plus
 * 8 bytes per line; when that does not fit, sort says so instead of sorting a part. */
/* "-k 2.3nr,4": fields and characters count from 1; to_field 0: to the end of the line */
struct sort_key {
    uint16_t field, chr, to_field, to_chr;
    bool numeric, reverse, fold, blanks;
};
#define SORT_KEYS 4

struct sorter {
    const char *base;
    bool numeric, fold;
    int sign;
    char sep;                           /* -t; 0: a field starts where blanks give way to text */
    bool whole;                         /* lines that compare equal are ordered by their bytes (not with -u) */
    int nkeys;
    struct sort_key keys[SORT_KEYS];
};

static bool blank(char c) { return c == ' ' || c == '\t'; }

/* The start of field n (from 1), or the end of the line */
static const char *field_start(const struct sorter *so, const char *s, int n)
{
    for (; n > 1 && *s; n--) {
        if (so->sep) {
            while (*s && *s != so->sep) s++;
            if (*s) s++;
        } else {
            while (blank(*s)) s++;
            while (*s && !blank(*s)) s++;
        }
    }
    return s;
}

static const char *key_span(const struct sorter *so, const struct sort_key *k, const char *line, int *len)
{
    const char *from = field_start(so, line, k->field);
    if (k->blanks) while (blank(*from)) from++;
    for (int i = 1; i < k->chr && *from; i++) from++;
    const char *to;
    if (!k->to_field) {
        to = from + strlen(from);
    } else {
        to = field_start(so, line, k->to_field);
        if (k->blanks) while (blank(*to)) to++;
        if (k->to_chr) {
            for (int i = 0; i < k->to_chr && *to; i++) to++;
        } else if (so->sep) {
            while (*to && *to != so->sep) to++;
        } else {
            while (blank(*to)) to++;
            while (*to && !blank(*to)) to++;
        }
    }
    *len = to > from ? (int)(to - from) : 0;
    return from;
}

/* -n: a sign, digits, a decimal fraction; anything else ends the number */
static int number_cmp(const char *x, const char *y)
{
    const char *p[2] = { x, y };
    long whole[2];
    const char *frac[2];
    bool neg[2];
    for (int i = 0; i < 2; i++) {
        const char *s = p[i];
        while (blank(*s)) s++;
        neg[i] = *s == '-';
        if (neg[i]) s++;
        long v = 0;
        while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
        whole[i] = neg[i] ? -v : v;
        frac[i] = *s == '.' ? s + 1 : "";
    }
    if (whole[0] != whole[1]) return whole[0] < whole[1] ? -1 : 1;
    const char *a = frac[0], *b = frac[1];
    int sa = neg[0] ? -1 : 1, sb = neg[1] ? -1 : 1;
    while ((*a >= '0' && *a <= '9') || (*b >= '0' && *b <= '9')) {
        int da = *a >= '0' && *a <= '9' ? sa * (*a++ - '0') : 0, db = *b >= '0' && *b <= '9' ? sb * (*b++ - '0') : 0;
        if (da != db) return da < db ? -1 : 1;
    }
    return 0;
}

static char folded(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }

static int text_cmp(const char *x, int lx, const char *y, int ly, bool fold)
{
    for (int i = 0; i < lx && i < ly; i++) {
        uint8_t a = (uint8_t)(fold ? folded(x[i]) : x[i]), b = (uint8_t)(fold ? folded(y[i]) : y[i]);
        if (a != b) return a < b ? -1 : 1;
    }
    return lx == ly ? 0 : lx < ly ? -1 : 1;
}

static inline int sort_cmp(const struct sorter *so, uint32_t a, uint32_t b)
{
    const char *x = so->base + a, *y = so->base + b;
    for (int i = 0; i < so->nkeys; i++) {
        const struct sort_key *k = &so->keys[i];
        int lx, ly, r;
        const char *kx = key_span(so, k, x, &lx), *ky = key_span(so, k, y, &ly);
        r = k->numeric ? number_cmp(kx, ky) : text_cmp(kx, lx, ky, ly, k->fold);
        if (r) return k->reverse ? -r : r;
    }
    if (!so->nkeys) {
        if (so->numeric) {
            int r = number_cmp(x, y);
            if (r) return r * so->sign;
        } else if (so->fold) {
            int r = text_cmp(x, (int)strlen(x), y, (int)strlen(y), true);
            if (r) return r * so->sign;
        }
    }
    /* -u: what -k, -n or -f call equal is one line. Without any of them only the same bytes are equal */
    if (!so->whole && (so->nkeys || so->numeric || so->fold)) return 0;
    const uint8_t *p = (const uint8_t *)x, *q = (const uint8_t *)y;
    while (*p && *p == *q) { p++; q++; }
    return (*p - *q) * so->sign;
}

/* One -k argument; false if it is not one */
static bool parse_key(const char *s, struct sorter *so)
{
    if (so->nkeys == SORT_KEYS) return false;
    struct sort_key *k = &so->keys[so->nkeys];
    bool any = false;
    k->chr = 1;
    for (int part = 0; part < 2; part++) {
        uint32_t field = 0, chr = 0;
        if (*s < '0' || *s > '9') return false;
        while (*s >= '0' && *s <= '9' && field < 10000) field = field * 10 + (uint32_t)(*s++ - '0');
        if (*s == '.')
            for (s++; *s >= '0' && *s <= '9' && chr < 10000; ) chr = chr * 10 + (uint32_t)(*s++ - '0');
        for (; *s && *s != ','; s++) {
            any = true;
            if (*s == 'n') k->numeric = true;
            else if (*s == 'r') k->reverse = true;
            else if (*s == 'f') k->fold = true;
            else if (*s == 'b') k->blanks = true;
            else return false;
        }
        if (!field) return false;
        if (part) { k->to_field = (uint16_t)field; k->to_chr = (uint16_t)chr; }
        else { k->field = (uint16_t)field; k->chr = (uint16_t)(chr ? chr : 1); }
        if (*s != ',') break;
        s++;
    }
    if (!any) { k->numeric = so->numeric; k->reverse = so->sign < 0; k->fold = so->fold; }   /* the options of the line */
    so->nkeys++;
    return !*s;
}

#define SORT_RUN 16

static uint32_t *merge_sort(const struct sorter *so, uint32_t *a, uint32_t *tmp, uint32_t n, struct tty *t)
{
    for (uint32_t lo = 0; lo < n; lo += SORT_RUN) {
        uint32_t hi = lo + SORT_RUN < n ? lo + SORT_RUN : n;
        for (uint32_t i = lo + 1; i < hi; i++) {
            uint32_t key = a[i], j = i;
            while (j > lo && sort_cmp(so, a[j - 1], key) > 0) { a[j] = a[j - 1]; j--; }
            a[j] = key;
        }
    }
    for (uint32_t w = SORT_RUN; w < n; w *= 2) {
        if (cmd_interrupted(t)) return NULL;
        for (uint32_t lo = 0; lo < n; lo += 2 * w) {
            uint32_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            uint32_t i = lo, j = mid, k = lo;
            if (mid == hi || sort_cmp(so, a[mid - 1], a[mid]) <= 0) {      /* already in order */
                memcpy(tmp + lo, a + lo, (size_t)(hi - lo) * sizeof(*a));
                continue;
            }
            while (i < mid && j < hi) tmp[k++] = sort_cmp(so, a[j], a[i]) < 0 ? a[j++] : a[i++];
            while (i < mid) tmp[k++] = a[i++];
            while (j < hi) tmp[k++] = a[j++];
        }
        uint32_t *swap = a; a = tmp; tmp = swap;
    }
    return a;
}

/* All input in one block, every line ending in '\n'. Returns NULL after a message. */
static char *slurp(struct tty *t, const char *cmd, int first, int argc, char **argv, uint32_t *len, int *rc)
{
    uint32_t cap = 0, n = 0;
    char *buf = NULL;
    bool have_stdin = first >= argc;
    for (int i = first; i < argc; i++) {
        struct vstat st;
        int r = sh_stat(argv[i], &st);
        if (!r && st.type == VT_DIR) r = VE_ISDIR;
        if (r) { cmd_perr(t, cmd, argv[i], r); *rc = 2; return NULL; }
        cap += st.size + 1;
        if (!strcmp(argv[i], "-")) have_stdin = true;
    }
    if (have_stdin) {
        if (!t->pipe) { cmd_err(t, "%s: no input: name a file, or use a pipe or '< file'", cmd); *rc = 2; return NULL; }
        cap += CMD_IOBUF;
    }
    buf = kmalloc((size_t)cap + 2);
    for (int i = first; buf && (i < argc || i == first); i++) {
        const char *path = input_name(i, argc, argv);
        int fd = path && strcmp(path, "-") ? sh_open(path, VO_READ) : -1, r;
        if (path && strcmp(path, "-") && fd < 0) { cmd_perr(t, cmd, path, fd); *rc = 2; kfree(buf); return NULL; }
        for (;;) {
            if (n == cap) {                     /* a pipe of unknown length (or a file that grew): double the block */
                char *bigger = cap < 0x40000000u ? krealloc(buf, (size_t)cap * 2 + 2) : NULL;
                if (!bigger) { kfree(buf); buf = NULL; break; }
                buf = bigger;
                cap *= 2;
            }
            if (cmd_interrupted(t)) { *rc = ST_INTR; if (fd >= 0) vfs_close(fd); kfree(buf); return NULL; }
            r = fd >= 0 ? vfs_read(fd, buf + n, cap - n) : shell_stdin_read(t, buf + n, (int)(cap - n < 0x100000 ? cap - n : 0x100000));
            if (r <= 0) break;
            n += (uint32_t)r;
        }
        if (fd >= 0) vfs_close(fd);
        if (buf && n && buf[n - 1] != '\n') buf[n++] = '\n';
    }
    if (!buf) { cmd_err(t, "%s: input too large for the free memory", cmd); *rc = 2; return NULL; }
    *len = n;
    return buf;
}

static int cmd_sort(struct tty *t, int argc, char **argv)
{
    uint32_t len = 0, n = 0;
    int first = 1, rc = 0, nk = 0;
    bool unique = false;
    const char *keys[SORT_KEYS], *out = NULL;
    struct sorter *so = kcalloc(1, sizeof(*so));
    if (!so) { cmd_err(t, "sort: out of memory"); return 2; }
    so->sign = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        if (!strcmp(argv[first], "--")) { first++; break; }
        for (const char *f = argv[first] + 1; *f; f++) {
            if (*f == 'r') so->sign = -1;
            else if (*f == 'n') so->numeric = true;
            else if (*f == 'f') so->fold = true;
            else if (*f == 'u') unique = true;
            else if (*f == 'k' || *f == 't' || *f == 'o') {
                const char *v = f[1] ? f + 1 : first + 1 < argc ? argv[++first] : NULL;
                if (!v || (*f == 'k' && nk == SORT_KEYS) || (*f == 't' && (!v[0] || v[1]))) { kfree(so); return USAGE; }
                if (*f == 'k') keys[nk++] = v;
                else if (*f == 't') so->sep = v[0];
                else out = v;
                break;
            } else { cmd_err(t, "sort: invalid option -- '%c'", *f); kfree(so); return USAGE; }
        }
    }
    for (int i = 0; i < nk; i++)                            /* after all options: a key takes them over */
        if (!parse_key(keys[i], so)) { cmd_err(t, "sort: invalid key: '%s'", keys[i]); kfree(so); return 2; }
    so->whole = !unique;
    char *buf = slurp(t, "sort", first, argc, argv, &len, &rc);
    if (!buf) { kfree(so); return rc; }
    for (const char *p = buf, *e = buf + len; p < e && (p = cmd_memchr(p, '\n', (size_t)(e - p))); p++) n++;
    uint32_t *idx = kmalloc(((size_t)n * 2 + 1) * sizeof(uint32_t));
    if (!idx) { kfree(buf); kfree(so); cmd_err(t, "sort: input too large for the free memory (%u lines)", (unsigned)n); return 2; }
    uint32_t k = 0;
    for (char *p = buf, *e = buf + len; p < e; ) {
        char *nl = cmd_memchr(p, '\n', (size_t)(e - p));
        idx[k++] = (uint32_t)(p - buf);
        *nl = 0;
        p = nl + 1;
    }
    so->base = buf;
    uint32_t *sorted = merge_sort(so, idx, idx + n, n, t);
    if (!sorted) rc = ST_INTR;
    int fd = -1;
    if (sorted && out) {                                    /* -o: the input is in memory, it may be the same file */
        fd = sh_open(out, VO_WRITE | VO_CREAT | VO_TRUNC);
        if (fd < 0) { rc = cmd_perr(t, "sort", out, fd) + 1; sorted = NULL; }
    }
    struct cout o;
    cout_open(&o, t);
    for (uint32_t i = 0; sorted && i < n && !o.dead; i++) {
        const char *s = buf + sorted[i];
        if (unique && i && !sort_cmp(so, sorted[i - 1], sorted[i])) continue;
        const char *end = cmd_memchr(s, 0, (size_t)(buf + len - s));
        if (fd >= 0) {
            if (vfs_write(fd, s, (uint32_t)(end - s)) != end - s || vfs_write(fd, "\n", 1) != 1) {
                cmd_err(t, "sort: %s: write error", out);
                rc = 2;
                break;
            }
            continue;
        }
        cout_write(&o, s, (int)(end - s));
        cout_putc(&o, '\n');
    }
    if (fd >= 0 && vfs_close(fd) < 0 && !rc) rc = 2;
    cout_close(&o);
    kfree(idx);
    kfree(buf);
    kfree(so);
    return rc;
}

/* ---- uniq ---- */
static int cmd_uniq(struct tty *t, int argc, char **argv)
{
    enum { C = 1, D = 2, U = 4 };
    uint32_t fl;
    int first = cmd_getopt(t, argc, argv, "cdu", &fl, NULL), rc = 0;
    if (first < 0 || argc - first > 1) return USAGE;
    struct cin in;
    if (cin_open(&in, t, "uniq", input_name(first, argc, argv))) return 1;
    char *prev = kmalloc((size_t)in.cap + 1), *s;
    if (!prev) { cin_close(&in); cmd_err(t, "uniq: out of memory"); return 1; }
    struct cout o;
    cout_open(&o, t);
    int plen = -1, len = 0;
    uint32_t run = 0;
    for (;;) {
        s = o.dead ? NULL : cin_line(&in, &len);
        if (s && plen == len && !memcmp(s, prev, (size_t)len)) { run++; continue; }
        if (plen >= 0 && !((fl & D) && run < 2) && !((fl & U) && run > 1)) {
            if (fl & C) cout_printf(&o, "%7u ", (unsigned)run);
            cout_write(&o, prev, plen);
            cout_putc(&o, '\n');
        }
        if (!s) break;
        memcpy(prev, s, (size_t)len);
        plen = len;
        run = 1;
    }
    if (in.intr) rc = ST_INTR;
    cout_close(&o);
    kfree(prev);
    cin_close(&in);
    return rc;
}

/* ---- cut ---- */
#define CUT_RANGES 16
struct range { uint32_t lo, hi; };

/* "1,3-5,7-" -> ranges (1-based, inclusive). Returns the count, or -1 for a bad list. */
static int parse_list(const char *s, struct range *r)
{
    int n = 0;
    while (*s) {
        uint32_t lo = 0, hi = 0;
        bool have_lo = false, dash = false, have_hi = false;
        if (n == CUT_RANGES) return -1;
        for (; *s >= '0' && *s <= '9'; s++) { lo = lo * 10 + (uint32_t)(*s - '0'); have_lo = true; }
        if (*s == '-') { dash = true; s++; }
        for (; *s >= '0' && *s <= '9'; s++) { hi = hi * 10 + (uint32_t)(*s - '0'); have_hi = true; }
        if ((!have_lo && !have_hi) || (have_lo && !lo) || (have_hi && !hi)) return -1;
        r[n].lo = have_lo ? lo : 1;
        r[n].hi = !dash ? lo : have_hi ? hi : 0xFFFFFFFFu;
        if (r[n].hi < r[n].lo) return -1;
        n++;
        if (*s == ',') s++;
        else if (*s) return -1;
    }
    return n ? n : -1;
}

static inline bool in_ranges(const struct range *r, int n, uint32_t v)
{
    for (int i = 0; i < n; i++) if (v >= r[i].lo && v <= r[i].hi) return true;
    return false;
}

static int cmd_cut(struct tty *t, int argc, char **argv)
{
    enum { D = 1, F = 2, C = 4, B = 8, S = 16 };
    uint32_t fl;
    const char *vals[5] = { 0 };
    struct range rg[CUT_RANGES];
    int first = cmd_getopt(t, argc, argv, "d:f:c:b:s", &fl, vals), rc = 0;
    if (first < 0) return USAGE;
    const char *list = (fl & F) ? vals[1] : (fl & C) ? vals[2] : (fl & B) ? vals[3] : NULL;
    if (!list || ((fl & F) && (fl & (C | B)))) { cmd_err(t, "cut: give one of -f LIST, -c LIST, -b LIST"); return 2; }
    int nr = parse_list(list, rg);
    if (nr < 0) { cmd_err(t, "cut: invalid list '%s' (like 1,3-5,7-; at most %d parts)", list, CUT_RANGES); return 2; }
    char delim = '\t';
    if (fl & D) {
        if (!vals[0][0] || vals[0][1]) { cmd_err(t, "cut: the delimiter must be a single character"); return 2; }
        delim = vals[0][0];
    }
    struct cin in;
    struct cout o;
    cout_open(&o, t);
    EACH_INPUT(i, first, argc) {
        char *s;
        int len;
        if (cin_open(&in, t, "cut", input_name(i, argc, argv))) { rc = 1; continue; }
        while (!o.dead && (s = cin_line(&in, &len))) {
            const char *e = s + len;
            if (!(fl & F)) {
                for (int k = 0; k < nr; k++) {          /* ranges are usually few and in order: copy whole spans */
                    if (k && rg[k].lo <= rg[k - 1].hi) continue;
                    if (rg[k].lo > (uint32_t)len) continue;
                    uint32_t hi = rg[k].hi < (uint32_t)len ? rg[k].hi : (uint32_t)len;
                    cout_write(&o, s + rg[k].lo - 1, (int)(hi - rg[k].lo + 1));
                }
            } else {
                const char *p = s, *d = cmd_memchr(s, delim, (size_t)len);
                if (!d) {                               /* no delimiter: the whole line, unless -s */
                    if (fl & S) continue;
                    cout_write(&o, s, len);
                } else {
                    bool any = false;
                    for (uint32_t f = 1; ; f++) {
                        const char *fe = d ? d : e;
                        if (in_ranges(rg, nr, f)) {
                            if (any) cout_putc(&o, delim);
                            cout_write(&o, p, (int)(fe - p));
                            any = true;
                        }
                        if (!d) break;
                        p = d + 1;
                        d = cmd_memchr(p, delim, (size_t)(e - p));
                    }
                }
            }
            if (!in.partial) cout_putc(&o, '\n');
        }
        if (in.intr) rc = ST_INTR;
        cin_close(&in);
    }
    cout_close(&o);
    return rc;
}

/* ---- tr ---- */
/* Expand "a-z", "\n", "[:digit:]" into the list of bytes. Returns the count (at most 256) or -1. */
static int tr_set(const char *s, uint8_t *out)
{
    static const struct { const char *name; const char *chars; } classes[] = {
        { "[:upper:]", "A-Z" }, { "[:lower:]", "a-z" }, { "[:digit:]", "0-9" }, { "[:alpha:]", "A-Za-z" },
        { "[:alnum:]", "0-9A-Za-z" }, { "[:space:]", " \t\n\r\v\f" }, { "[:punct:]", "!-/:-@[-`{-~" },
    };
    int n = 0;
    while (*s) {
        bool cls = false;
        for (unsigned k = 0; k < sizeof(classes) / sizeof(classes[0]); k++) {
            size_t l = strlen(classes[k].name);
            if (strncmp(s, classes[k].name, l)) continue;
            int m = tr_set(classes[k].chars, out + n);      /* one level: class bodies hold no classes */
            if (m < 0 || n + m > 256) return -1;
            n += m;
            s += l;
            cls = true;
            break;
        }
        if (cls) continue;
        int lo = (uint8_t)*s++, hi;
        if (lo == '\\' && *s) lo = escape(&s) & 255;
        hi = lo;
        if (s[0] == '-' && s[1]) {
            s++;
            hi = (uint8_t)*s++;
            if (hi == '\\' && *s) hi = escape(&s) & 255;
            if (hi < lo) return -1;
        }
        for (int c = lo; c <= hi; c++) {
            if (n == 256) return -1;
            out[n++] = (uint8_t)c;
        }
    }
    return n;
}

static int cmd_tr(struct tty *t, int argc, char **argv)
{
    enum { D = 1, S = 2, C = 4 };
    uint32_t fl;
    int first = cmd_getopt(t, argc, argv, "dsc", &fl, NULL);
    int nsets = argc - first, want = (fl & D) ? ((fl & S) ? 2 : 1) : (fl & S) ? 1 : 2;
    if (first < 0 || nsets < want || nsets > 2 || (nsets == 2 && want == 1 && (fl & D))) return USAGE;
    uint8_t *tab = kmalloc(256 * 5);            /* set1, set2, map, delete?, squeeze? */
    if (!tab) { cmd_err(t, "tr: out of memory"); return 1; }
    uint8_t *s1 = tab, *s2 = tab + 256, *map = tab + 512, *del = tab + 768, *sq = tab + 1024;
    int n1 = tr_set(argv[first], s1), n2 = nsets == 2 ? tr_set(argv[first + 1], s2) : 0;
    if (n1 < 0 || n2 < 0 || (nsets == 2 && !(fl & D) && !n2)) {
        cmd_err(t, "tr: invalid set (ranges like a-z, escapes like \\n, classes like [:upper:])");
        kfree(tab);
        return 2;
    }
    memset(del, 0, 512);
    for (int c = 0; c < 256; c++) map[c] = (uint8_t)c;
    if (fl & C) {                               /* complement: every byte that is not in set1, in order */
        memset(sq, 0, 256);
        for (int i = 0; i < n1; i++) sq[s1[i]] = 1;
        n1 = 0;
        for (int c = 0; c < 256; c++) if (!sq[c]) s1[n1++] = (uint8_t)c;
        memset(sq, 0, 256);
    }
    if (fl & D) {
        for (int i = 0; i < n1; i++) del[s1[i]] = 1;
        for (int i = 0; (fl & S) && i < n2; i++) sq[s2[i]] = 1;
    } else {
        for (int i = 0; nsets == 2 && i < n1; i++) map[s1[i]] = s2[i < n2 ? i : n2 - 1];
        if (fl & S) for (int i = 0; i < (nsets == 2 ? n2 : n1); i++) sq[(nsets == 2 ? s2 : s1)[i]] = 1;
    }
    struct cin in;
    int rc = 0, n, last = -1;
    if (cin_open(&in, t, "tr", NULL)) { kfree(tab); return 1; }
    while ((n = cin_fill(&in)) > 0) {
        uint8_t *p = (uint8_t *)in.buf;
        int w = 0;
        if (fl & (D | S)) {
            for (int i = 0; i < n; i++) {
                if (del[p[i]]) continue;
                uint8_t c = map[p[i]];
                if (sq[c] && c == last) continue;
                last = c;
                p[w++] = c;
            }
        } else {
            for (int i = 0; i < n; i++) p[i] = map[p[i]];
            w = n;
        }
        if (w) t->write(t, in.buf, w);
        in.pos = in.n;
        if (t->gone && *t->gone) break;
    }
    if (in.intr) rc = ST_INTR;
    cin_close(&in);
    kfree(tab);
    return rc;
}

/* ---- tee ---- */
#define TEE_FILES 8

static int cmd_tee(struct tty *t, int argc, char **argv)
{
    uint32_t fl;
    int first = cmd_getopt(t, argc, argv, "a", &fl, NULL), fds[TEE_FILES], nf = 0, rc = 0, n;
    if (first < 0) return USAGE;
    if (argc - first > TEE_FILES) { cmd_err(t, "tee: too many files (max %d)", TEE_FILES); return 2; }
    struct cin in;
    bool lost = false;
    if (cin_open(&in, t, "tee", NULL)) return 1;
    for (int i = first; i < argc; i++) {
        int fd = sh_open(argv[i], VO_WRITE | VO_CREAT | (fl ? VO_APPEND : VO_TRUNC));
        if (fd < 0) { cmd_perr(t, "tee", argv[i], fd); rc = 1; continue; }
        fds[nf++] = fd;
    }
    /* lost output ends the command: an endless input would otherwise be read for ever */
    while (!lost && (n = cin_fill(&in)) > 0) {
        t->write(t, in.buf, n);
        for (int i = 0; i < nf; i++) {
            if (fds[i] < 0) continue;
            int w = vfs_write(fds[i], in.buf, (uint32_t)n);
            if (w != n) {
                cmd_err(t, "tee: write error: %s", w < 0 ? vfs_strerror(w) : "No space left on device");
                vfs_close(fds[i]);
                fds[i] = -1;
                rc = 1;
                lost = true;
                sh_stage_write_failed(t);
            }
        }
        in.pos = in.n;
        if (t->gone && *t->gone) break;
    }
    for (int i = 0; i < nf; i++) {
        int err = fds[i] >= 0 ? vfs_close(fds[i]) : 0;
        if (err < 0) { cmd_err(t, "tee: write error: %s", vfs_strerror(err)); rc = 1; sh_stage_write_failed(t); }
    }
    if (in.intr) rc = ST_INTR;
    cin_close(&in);
    return rc;
}

/* ---- seq, yes ---- */
static int put_long(char *buf, long v)
{
    char tmp[24];
    int n = 0, len = 0;
    unsigned long u = v < 0 ? 0ul - (unsigned long)v : (unsigned long)v;
    do { tmp[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) buf[len++] = '-';
    while (n) buf[len++] = tmp[--n];
    return len;
}

static int cmd_seq(struct tty *t, int argc, char **argv)
{
    long a[3] = { 1, 1, 1 };
    const char *sep = "\n";
    int first = 1, n;
    if (argc > 2 && !strcmp(argv[1], "-s")) { sep = argv[2]; first = 3; }
    n = argc - first;
    if (n < 1 || n > 3) return USAGE;
    for (int i = 0; i < n; i++)
        if (!cmd_parse_long(argv[first + i], &a[n == 1 ? 2 : n == 2 ? i * 2 : i])) {
            cmd_err(t, "seq: invalid number: '%s'", argv[first + i]);
            return 2;
        }
    long from = a[0], step = a[1], to = a[2];
    if (!step) { cmd_err(t, "seq: the increment must not be 0"); return 2; }
    struct cout o;
    char num[24];
    int seplen = (int)strlen(sep);
    bool any = false;
    cout_open(&o, t);
    for (long v = from; !o.dead && (step > 0 ? v <= to : v >= to); v += step) {
        if (any) cout_write(&o, sep, seplen);
        cout_write(&o, num, put_long(num, v));
        any = true;
    }
    if (any) cout_putc(&o, '\n');
    n = o.dead && !(t->gone && *t->gone) ? ST_INTR : 0;
    cout_close(&o);
    return n;
}

static int cmd_yes(struct tty *t, int argc, char **argv)
{
    struct cout o;
    cout_open(&o, t);
    while (!o.dead) {
        if (argc < 2) cout_putc(&o, 'y');
        for (int i = 1; i < argc; i++) { if (i > 1) cout_putc(&o, ' '); cout_puts(&o, argv[i]); }
        cout_putc(&o, '\n');
    }
    int rc = t->gone && *t->gone ? 0 : ST_INTR;
    cout_close(&o);
    return rc;
}

/* ---- basename, dirname ---- */
static int cmd_basename(struct tty *t, int argc, char **argv)
{
    PATH_BUF(name);
    if (!name) return 1;
    if (argc < 2 || argc > 3) return USAGE;
    size_t len = strlcpy(name, argv[1], VPATH_MAX);
    if (len >= VPATH_MAX) len = VPATH_MAX - 1;
    while (len > 1 && name[len - 1] == '/') name[--len] = 0;
    const char *b = len > 1 ? path_basename(name) : name;
    size_t bl = strlen(b), sl = argc == 3 ? strlen(argv[2]) : 0;
    if (sl && sl < bl && !strcmp(b + bl - sl, argv[2])) bl -= sl;
    name[(b - name) + bl] = '\n';
    t->write(t, b, (int)bl + 1);
    return 0;
}

static int cmd_dirname(struct tty *t, int argc, char **argv)
{
    PATH_BUF(name);
    if (!name) return 1;
    if (argc != 2) return USAGE;
    size_t len = strlcpy(name, argv[1], VPATH_MAX);
    if (len >= VPATH_MAX) len = VPATH_MAX - 1;
    while (len > 1 && name[len - 1] == '/') name[--len] = 0;
    char *slash = strrchr(name, '/');
    if (!slash) strcpy(name, ".");
    else {
        while (slash > name && slash[-1] == '/') slash--;
        slash[slash == name ? 1 : 0] = 0;
    }
    tprintf(t, "%s\n", name);
    return 0;
}

/* ---- hexdump, xxd ---- */
static const char hexdigits[] = "0123456789abcdef";

static char *put_hex(char *p, uint32_t v, int digits)
{
    for (int i = digits - 1; i >= 0; i--) *p++ = hexdigits[(v >> (4 * i)) & 15];
    return p;
}

/* hexdump [-C] [-n N] [file]     canonical dump: offset, 16 hex bytes, text
 * xxd [-p] [-l N] [file]         "offset: hhhh hhhh ...  text", or with -p plain hex, 30 bytes per line */
static int cmd_hexdump(struct tty *t, int argc, char **argv)
{
    enum { C = 1, N = 2, P = 4, L = 8 };
    bool xxd = argv[0][0] == 'x';
    uint32_t fl, limit = 0xFFFFFFFFu, off = 0;
    const char *vals[4] = { 0 };
    int first = cmd_getopt(t, argc, argv, xxd ? "Cn:pl:" : "Cn:", &fl, vals), rc = 0;
    if (first < 0 || argc - first > 1) return USAGE;
    const char *lim = (fl & N) ? vals[1] : (fl & L) ? vals[3] : NULL;
    if (lim && !parse_u32(lim, &limit)) { cmd_err(t, "%s: invalid number: '%s'", argv[0], lim); return 2; }
    struct cin in;
    struct cout o;
    if (cin_open(&in, t, argv[0], input_name(first, argc, argv))) return 1;
    cout_open(&o, t);
    int per = (fl & P) ? 30 : 16;
    char line[96];
    while (limit && !o.dead) {
        int have = in.n - in.pos;
        if (have < per && !in.eof) { have = cin_fill(&in); if (have < per && !in.eof) continue; }
        if (!have) break;
        int n = have < per ? have : per;
        if ((uint32_t)n > limit) n = (int)limit;
        const uint8_t *b = (const uint8_t *)in.buf + in.pos;
        char *p = line;
        if (fl & P) {
            for (int i = 0; i < n; i++) p = put_hex(p, b[i], 2);
        } else {
            p = put_hex(p, off, 8);
            *p++ = xxd ? ':' : ' ';
            for (int i = 0; i < 16; i++) {
                if (xxd ? !(i & 1) : true) *p++ = ' ';
                if (!xxd && i == 8) *p++ = ' ';
                if (i < n) p = put_hex(p, b[i], 2);
                else { *p++ = ' '; *p++ = ' '; }
            }
            *p++ = ' '; *p++ = ' ';
            if (!xxd) *p++ = '|';
            for (int i = 0; i < n; i++) *p++ = b[i] >= 0x20 && b[i] < 0x7F ? (char)b[i] : '.';
            if (!xxd) *p++ = '|';
        }
        *p++ = '\n';
        cout_write(&o, line, (int)(p - line));
        in.pos += n;
        off += (uint32_t)n;
        limit -= (uint32_t)n;
    }
    if (!xxd && !(fl & P)) { char *p = put_hex(line, off, 8); *p++ = '\n'; cout_write(&o, line, (int)(p - line)); }
    if (in.intr) rc = ST_INTR;
    cout_close(&o);
    cin_close(&in);
    return rc;
}

const struct cmd text_cmds[] = {
    { "echo",     "[-n] [-e] [text...]",       "print arguments (-n: no newline, -e: \\n \\t \\xHH escapes)", cmd_echo, 0 },
    { "printf",   "<format> [arg...]",         "formatted output: %s %c %d %u %x %o %b %%, escapes", cmd_printf, 0 },
    { "head",     "[-n N] [-c N] [file...]",   "first lines (or bytes) of files or of the input", cmd_head, 0 },
    { "tail",     "[-f] [-n [+]N] [-c N] [file...]",   "last lines (or bytes) of files or of the input", cmd_tail, 0 },
    { "wc",       "[-lwc] [file...]",          "count lines, words and bytes", cmd_wc, 0 },
    { "sort",     "[-rnfu] [-t c] [-k f[,f]] [-o file] [file...]", "sort lines (-r reverse, -n numeric, -u unique, -k by field)", cmd_sort, 0 },
    { "uniq",     "[-cdu] [file]",             "collapse repeated adjacent lines (-c count, -d only repeated, -u only unique)", cmd_uniq, 0 },
    { "cut",      "-f LIST [-d C] [-s] | -c LIST [file...]", "print selected fields or characters of each line", cmd_cut, 0 },
    { "tr",       "[-cds] <set1> [set2]",      "translate, delete (-d) or squeeze (-s) characters of the input", cmd_tr, 0 },
    { "tee",      "[-a] [file...]",            "copy the input to the output and to files", cmd_tee, 0 },
    { "seq",      "[-s sep] [first [step]] <last>", "print a sequence of numbers", cmd_seq, 0 },
    { "yes",      "[text]",                    "print a line again and again", cmd_yes, 0 },
    { "basename", "<path> [suffix]",           "last component of a path", cmd_basename, 0 },
    { "dirname",  "<path>",                    "path without its last component", cmd_dirname, 0 },
    { "hexdump",  "[-C] [-n N] [file]",        "hex dump with offsets and text", cmd_hexdump, 0 },
    { "xxd",      "[-p] [-l N] [file]",        "hex dump (-p: plain hex only)", cmd_hexdump, 0 },
    { NULL, NULL, NULL, NULL, 0 }
};
