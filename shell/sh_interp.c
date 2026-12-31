/* The shell language: words and expansion, && || ;, if/while/for, variables, scripts.
 *
 * A piece of text (one typed line, a script file) is executed in place by run_text(): it scans one "list"
 * (commands joined by && || |) at a time and runs it. Block structure (if/while/for) is kept in an explicit
 * array of frames, never by recursion, and loops jump back by position in the text. The text is always
 * checked first by a dry run that only follows the structure, so a syntax error is reported before anything
 * of the script has run. */
#include "sh.h"
#include "proc.h"
#include "cmdio.h"
#include "utf8.h"
#include "vfs.h"

/* Exit status of the last list each task ran: 0 = ok, 1 = failed, 126 = not allowed, 127 = not found,
 * 130 = interrupted. sshd reports it to the client of "ssh host command". */
static uint8_t last_status[MAX_TASKS];
int shell_last_status(void) { return last_status[current_task - tasks]; }

/* A message is one write where it fits: a longer one (a long path) goes out in pieces, never cut */
struct msg { struct tty *t; char buf[128]; int n; };
static void msg_put(void *ctx, char c)
{
    struct msg *m = ctx;
    if (m->n == (int)sizeof(m->buf)) { m->t->write(m->t, m->buf, m->n); m->n = 0; }
    m->buf[m->n++] = c;
}

void sh_message(struct tty *t, const char *fmt, ...)
{
    struct msg m;
    m.t = tty_err(t);
    m.n = 0;
    va_list ap;
    va_start(ap, fmt);
    kvfmt(msg_put, &m, fmt, ap);
    va_end(ap);
    msg_put(&m, '\n');
    m.t->write(m.t, m.buf, m.n);
}

void sh_session_init(struct session *ss, struct tty *t, bool interactive)
{
    memset(ss, 0, sizeof(*ss));
    ss->t = t;
    ss->interactive = interactive;
    if (user_by_uid(current_task->uid, &ss->user)) {
        ksnprintf(ss->user.name, sizeof(ss->user.name), "%u", (unsigned)current_task->uid);
        strlcpy(ss->user.home, "/", sizeof(ss->user.home));
    }
}

/* ---- variables ---- */
static bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static bool valid_name(const char *s, int len)
{
    if (len <= 0 || len >= VAR_NAME_MAX) return false;
    for (int i = 0; i < len; i++)
        if (!is_alpha(s[i]) && !(i && is_digit(s[i]))) return false;
    return true;
}

static struct var *find_var(struct session *ss, const char *name, int len)
{
    for (int i = 0; i < MAX_VARS; i++) {
        struct var *v = &ss->vars[i];
        if (v->name[0] && !strncmp(v->name, name, (size_t)len) && !v->name[len]) return v;
    }
    return NULL;
}

/* Returns 0, or 1 after printing why not */
static int set_var(struct session *ss, const char *name, int len, const char *val)
{
    char shown[VAR_NAME_MAX + 8];
    strlcpy(shown, name, (size_t)(len < VAR_NAME_MAX + 7 ? len : VAR_NAME_MAX + 7) + 1);
    if (!valid_name(name, len)) { sh_message(ss->t, "-sh: `%s': not a valid identifier", shown); return 1; }
    if (strlen(val) >= VAR_VAL_MAX) { sh_message(ss->t, "-sh: %s: value too long (max %d)", shown, VAR_VAL_MAX - 1); return 1; }
    struct var *v = find_var(ss, name, len);
    for (int i = 0; !v && i < MAX_VARS; i++)
        if (!ss->vars[i].name[0]) v = &ss->vars[i];
    if (!v) { sh_message(ss->t, "-sh: too many variables (max %d)", MAX_VARS); return 1; }
    if (!v->name[0]) v->exported = len == 4 && !strncmp(name, "PATH", 4);    /* PATH is always handed on */
    memcpy(v->name, name, (size_t)len);
    v->name[len] = 0;
    strlcpy(v->val, val, sizeof(v->val));
    return 0;
}

/* A shell of its own started from this one ("sh file") gets the exported variables, not the others */
static void inherit_vars(struct session *to, const struct session *from)
{
    int n = 0;
    for (int i = 0; i < MAX_VARS; i++)
        if (from->vars[i].name[0] && from->vars[i].exported) to->vars[n++] = from->vars[i];
}

/* The environment for a program: the exported variables as "NAME=value", NULL at the end, in one heap block
 * that the caller frees. NULL when nothing is exported (or there is no memory: the program then gets only what
 * the loader sets). */
static char **make_env(const struct session *ss)
{
    size_t text = 0;
    int n = 0;
    for (int i = 0; i < MAX_VARS; i++) {
        const struct var *v = &ss->vars[i];
        if (v->name[0] && v->exported) { n++; text += strlen(v->name) + strlen(v->val) + 2; }
    }
    if (!n) return NULL;
    char **env = kmalloc((size_t)(n + 1) * sizeof(char *) + text);
    if (!env) return NULL;
    char *s = (char *)(env + n + 1), *end = s + text;
    int k = 0;
    for (int i = 0; i < MAX_VARS; i++) {
        const struct var *v = &ss->vars[i];
        if (!v->name[0] || !v->exported) continue;
        env[k++] = s;
        s += ksnprintf(s, (size_t)(end - s), "%s=%s", v->name, v->val) + 1;
    }
    env[k] = NULL;
    return env;
}

static const char *var_value(struct interp *ip, const char *name, int len)
{
    struct session *ss = ip->ss;
    if (len == 1) {
        char c = name[0];
        if (c == '?') { ksnprintf(ip->tmp, sizeof(ip->tmp), "%d", ss->status); return ip->tmp; }
        if (c == '#') { ksnprintf(ip->tmp, sizeof(ip->tmp), "%d", ip->npp); return ip->tmp; }
        if (c == '0') return ip->name0 ? ip->name0 : "sh";
        if (c >= '1' && c <= '9') return c - '1' < ip->npp ? ip->pp[c - '1'] : "";
    }
    struct var *v = find_var(ss, name, len);
    if (v) return v->val;
    if (len == 4 && !strncmp(name, "USER", 4)) return ss->user.name;
    if (len == 4 && !strncmp(name, "HOME", 4)) return ss->user.home;
    if (len == 3 && !strncmp(name, "PWD", 3)) return current_task->cwd;
    if (len == 4 && !strncmp(name, "PATH", 4)) return PATH_DEFAULT;
    if (len == 8 && !strncmp(name, "HOSTNAME", 8)) {
        strlcpy(ip->tmp, "meoos", sizeof(ip->tmp));
        int fd = vfs_open("/etc/hostname", VO_READ);
        if (fd >= 0) {
            int n = vfs_read(fd, ip->tmp, (uint32_t)sizeof(ip->tmp) - 1);
            vfs_close(fd);
            if (n > 0) {
                ip->tmp[n] = 0;
                ip->tmp[strcspn(ip->tmp, "\r\n")] = 0;
            }
        }
        return ip->tmp;
    }
    return "";
}

/* ---- lexer ---- */
static bool is_blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static const char *skip_blank(const char *p)
{
    for (;;) {
        if (is_blank(*p)) p++;
        else if (p[0] == '\\' && p[1] == '\n') p += 2;      /* line continuation */
        else return p;
    }
}

/* Separators between lists: newlines, ';' and whole-line comments */
static const char *skip_sep(const char *p)
{
    for (;;) {
        p = skip_blank(p);
        if (*p == '\n' || *p == ';') p++;
        else if (*p == '#') { while (*p && *p != '\n') p++; }
        else return p;
    }
}

/* End of the command substitution that starts at p ("$(" or a backquote): the position just after its
 * closing ")" or backquote, or NULL when it is not closed */
static const char *subst_end(const char *p)
{
    if (*p == '`') {
        for (p++; *p && *p != '`'; p++) if (*p == '\\' && p[1]) p++;
        return *p ? p + 1 : NULL;
    }
    int depth = 0;
    for (p += 2; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '\'') { p = strchr(p + 1, '\''); if (!p) return NULL; }
        else if (*p == '"') { for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++; if (!*p) return NULL; }
        else if (*p == '(') depth++;
        else if (*p == ')' && depth-- == 0) return p + 1;
    }
    return NULL;
}

/* End of the word that starts at p; sets ip->open when a quote or a backslash runs into the end */
static const char *scan_word(struct interp *ip, const char *p)
{
    for (;;) {
        char c = *p;
        if (!c || is_blank(c) || c == '\n' || c == ';' || c == '&' || c == '|' || c == '<' || c == '>') return p;
        if (c == '\\') {
            if (!p[1]) { ip->open = true; return p + 1; }
            p += 2;
        } else if (c == '$' && p[1] == '(' && p[2] == '(') {        /* $(( a + b )) may contain blanks */
            int depth = 0;
            p += 3;
            while (*p && !(depth == 0 && p[0] == ')' && p[1] == ')')) {
                if (*p == '(') depth++;
                else if (*p == ')') depth--;
                p++;
            }
            if (!*p) { ip->open = true; return p; }
            p += 2;
        } else if ((c == '$' && p[1] == '(') || c == '`') {       /* $(command) may contain blanks, | and ; */
            const char *q = subst_end(p);
            if (!q) { ip->open = true; return p + strlen(p); }
            p = q;
        } else if (c == '\'') {
            const char *q = strchr(p + 1, '\'');
            if (!q) { ip->open = true; return p + strlen(p); }
            p = q + 1;
        } else if (c == '"') {
            p++;
            while (*p && *p != '"') {
                const char *q = (*p == '$' && p[1] == '(' && p[2] != '(') || *p == '`' ? subst_end(p) : NULL;
                p = q ? q : p + ((*p == '\\' && p[1]) ? 2 : 1);
            }
            if (!*p) { ip->open = true; return p; }
            p++;
        } else {
            p++;
        }
    }
}

/* End of the list that starts at p: at a newline, ';', a comment, a lone '&' (background) or the end */
static const char *find_list_end(struct interp *ip, const char *p)
{
    for (;;) {
        p = skip_blank(p);
        char c = *p;
        if (!c || c == '\n' || c == ';' || c == '#') return p;
        if (c == '&') {
            if (p[1] != '&') return p;
            p += 2;
        } else if (c == '>' && p[1] == '&') {                       /* 2>&1, >&2: not the background '&' */
            p += 2;
        } else if (c == '|' || c == '<' || c == '>') {
            p++;
        } else {
            p = scan_word(ip, p);
        }
    }
}

enum { K_END, K_WORD, K_PIPE, K_AND, K_OR, K_GT, K_GTGT, K_LT, K_BAD, K_ERR, K_ERRAPP, K_ERR2OUT, K_OUT2ERR, K_NOP };

static int lex(struct interp *ip, const char **pp, const char *e, const char **ws, const char **we)
{
    const char *p = skip_blank(*pp);
    if (p >= e) { *pp = e; return K_END; }
    char c = *p;
    if (c == '|') { if (p[1] == '|') { *pp = p + 2; return K_OR; } *pp = p + 1; return K_PIPE; }
    if (c == '&') { if (p[1] == '&') { *pp = p + 2; return K_AND; } *pp = p + 1; return K_BAD; }
    if (c == '2' && p[1] == '>') {                              /* the error stream */
        if (p[2] == '&' && p[3] == '1') { *pp = p + 4; return K_ERR2OUT; }
        if (p[2] == '>') { *pp = p + 3; return K_ERRAPP; }
        *pp = p + 2;
        return K_ERR;
    }
    if (c == '1' && p[1] == '>' && p[2] != '&') { p++; c = '>'; }  /* 1> is > */
    if (c == '>') {
        if (p[1] == '&') { *pp = p + (p[2] ? 3 : 2); return p[2] == '2' ? K_OUT2ERR : p[2] == '1' ? K_NOP : K_BAD; }
        if (p[1] == '>') { *pp = p + 2; return K_GTGT; }
        *pp = p + 1;
        return K_GT;
    }
    if (c == '<') { *pp = p + 1; return K_LT; }
    *ws = p;
    *we = scan_word(ip, p);
    *pp = *we;
    return K_WORD;
}

static int syntax_near(struct interp *ip, const char *what)
{
    if (!ip->bad) sh_message(ip->ss->t, "-sh: syntax error near unexpected token `%s'", what);
    ip->bad = true;
    return 0;
}

static int sh_error(struct interp *ip, const char *text)
{
    if (!ip->bad) sh_message(ip->ss->t, "-sh: %s", text);
    ip->bad = true;
    return 0;
}


/* ---- $(( )) : integers with + - * / % and parentheses, variables by name ---- */
struct arith { struct interp *ip; const char *p, *end; bool err, div0; int depth; };

static void ar_space(struct arith *a) { while (a->p < a->end && (is_blank(*a->p) || *a->p == '\n')) a->p++; }

static long ar_sum(struct arith *a);

static long ar_atom(struct arith *a)
{
    ar_space(a);
    if (a->p >= a->end || ++a->depth > 12) { a->err = true; return 0; }
    long v = 0;
    char c = *a->p;
    if (c == '-' || c == '+') {
        a->p++;
        v = ar_atom(a);
        if (c == '-') v = -v;
    } else if (c == '(') {
        a->p++;
        v = ar_sum(a);
        ar_space(a);
        if (a->p < a->end && *a->p == ')') a->p++; else a->err = true;
    } else if (is_digit(c)) {
        while (a->p < a->end && is_digit(*a->p)) v = v * 10 + (*a->p++ - '0');
    } else {
        const char *name;
        int len;
        bool brace = false;
        if (c == '$') a->p++;
        if (a->p < a->end && *a->p == '{') { brace = true; a->p++; }
        name = a->p;
        if (a->p < a->end && strchr("?#0123456789", *a->p) && c == '$') a->p++;
        else while (a->p < a->end && (is_alpha(*a->p) || is_digit(*a->p))) a->p++;
        len = (int)(a->p - name);
        if (brace) { if (a->p < a->end && *a->p == '}') a->p++; else a->err = true; }
        if (len == 0) { a->err = true; }
        else {
            const char *val = var_value(a->ip, name, len);
            bool neg = *val == '-';
            if (neg) val++;
            if (!*val) val = "0";
            for (; *val; val++) {
                if (!is_digit(*val)) { a->err = true; break; }
                v = v * 10 + (*val - '0');
            }
            if (neg) v = -v;
        }
    }
    a->depth--;
    return v;
}

static long ar_prod(struct arith *a)
{
    long v = ar_atom(a);
    for (;;) {
        ar_space(a);
        if (a->p >= a->end || !strchr("*/%", *a->p)) return v;
        char op = *a->p++;
        long r = ar_atom(a);
        if (op == '*') v *= r;
        else if (!r) { a->div0 = !a->err; a->err = true; return 0; }
        else v = op == '/' ? v / r : v % r;
    }
}

static long ar_sum(struct arith *a)
{
    long v = ar_prod(a);
    for (;;) {
        ar_space(a);
        if (a->p >= a->end || (*a->p != '+' && *a->p != '-')) return v;
        char op = *a->p++;
        long r = ar_prod(a);
        v = op == '+' ? v + r : v - r;
    }
}

/* Evaluate the text between $(( and )). Returns NULL, or what is wrong with it. */
static const char *arith_eval(struct interp *ip, const char *p, const char *end, long *out)
{
    struct arith a = { ip, p, end, false, false, 0 };
    *out = ar_sum(&a);
    ar_space(&a);
    if (a.div0) return "division by zero in $(( ))";
    return !a.err && a.p == a.end ? NULL : "arithmetic syntax error in $(( ))";
}

/* ---- expansion of one word into the pool ---- */
#define ADD(ch) do { if (ip->plen >= POOL_MAX - 2) return sh_error(ip, "argument list too long"); ip->pool[ip->plen++] = (ch); } while (0)

static bool push_word(struct interp *ip, int wstart, bool assign)
{
    if (ip->argc >= ARGV_MAX) return sh_error(ip, "too many words in one command");
    if (ip->plen >= POOL_MAX - 1) return sh_error(ip, "argument list too long");
    ip->pool[ip->plen++] = 0;
    ip->wassign[ip->argc] = assign;
    ip->argv[ip->argc++] = ip->pool + wstart;
    return true;
}

/* ---- wildcards: * ? [a-z] [!a-z] in any component of a path ----
 * In a word that contains an unquoted wildcard, every character that came from quotes, a backslash, a variable
 * or a command substitution is stored with QMARK in front of it: it stands for itself in the pattern. */
#define QMARK '\x01'

static bool is_glob_char(char c) { return c == '*' || c == '?' || c == '['; }

/* Does the raw word contain a wildcard outside quotes? ("[" counts only with a closing "]") */
static bool word_has_glob(const char *p, const char *we)
{
    while (p < we) {
        char c = *p;
        if (c == '\\') { p += 2; continue; }
        if (c == '\'') { for (p++; p < we && *p != '\''; p++) { } p++; continue; }
        if (c == '"') { for (p++; p < we && *p != '"'; p++) if (*p == '\\') p++; p++; continue; }
        if (c == '`' || (c == '$' && p + 1 < we && p[1] == '(')) {
            const char *q = subst_end(p);
            if (!q || q > we) return false;
            p = q;
            continue;
        }
        if (c == '$' && p + 1 < we) { p += 2; continue; }      /* $? and $* are not wildcards */
        if (c == '*' || c == '?') return true;
        if (c == '[') for (const char *q = p + 2; q < we; q++) if (*q == ']') return true;
        p++;
    }
    return false;
}

/* The character at p: its length and code point. Patterns and names are UTF-8, so "?" and a "[set]"
 * stand for a whole character, not a byte. A byte that is not well-formed UTF-8 is a character of its
 * own, with a value no real character has. */
static int glob_char(const char *p, const char *end, uint32_t *cp)
{
    int n = utf8_decode(p, (int)(end - p), cp);
    if (n > 0) return n;
    *cp = 0x110000u + (uint8_t)*p;
    return 1;
}

/* Match a character against the class that starts at p ("[..."). Returns the position after the class,
 * or NULL if it is not closed (then "[" is an ordinary character). Ranges are by code point. */
static const char *class_match(const char *p, const char *pe, uint32_t c, bool *ok)
{
    const char *q = p + 1;
    bool neg = q < pe && (*q == '!' || *q == '^'), hit = false;
    if (neg) q++;
    for (bool first = true; q < pe && (first || *q != ']'); first = false) {
        uint32_t lo, hi;
        if (*q == QMARK && q + 1 < pe) q++;
        q += glob_char(q, pe, &lo);
        hi = lo;
        if (q + 1 < pe && *q == '-' && q[1] != ']') {
            q++;
            if (*q == QMARK && q + 1 < pe) q++;
            q += glob_char(q, pe, &hi);
        }
        if (c >= lo && c <= hi) hit = true;
    }
    if (q >= pe) return NULL;
    *ok = hit != neg;
    return q + 1;
}

/* Does the name match the pattern [p, pe)? Iterative: a "*" is retried from the next character on a mismatch. */
static bool glob_match(const char *p, const char *pe, const char *s)
{
    const char *star = NULL, *ss = NULL, *se = s + strlen(s);
    while (s < se) {
        uint32_t sc, pc;
        int sn = glob_char(s, se, &sc);
        if (p < pe && *p == '*') { star = ++p; ss = s; continue; }
        if (p < pe) {
            bool ok;
            const char *np;
            if (*p == QMARK && p + 1 < pe) { np = p + 1 + glob_char(p + 1, pe, &pc); ok = pc == sc; }
            else if (*p == '?') { ok = true; np = p + 1; }
            else if (*p == '[' && (np = class_match(p, pe, sc, &ok))) { }
            else { np = p + glob_char(p, pe, &pc); ok = pc == sc; }
            if (ok) { p = np; s += sn; continue; }
        }
        if (!star) return false;
        p = star;
        ss += glob_char(ss, se, &sc);
        s = ss;
    }
    while (p < pe && *p == '*') p++;
    return p == pe;
}

struct glob {
    struct interp *ip;
    int  count;
    bool fail;                  /* too many or too long results, or too many levels: reported, stop */
    char path[VPATH_MAX];
    char pat[VPATH_MAX];
};

static void glob_fail(struct glob *g, const char *why)
{
    sh_error(g->ip, why);
    g->fail = true;
}

static void glob_add(struct glob *g)
{
    struct interp *ip = g->ip;
    int wstart = ip->plen;
    size_t len = strlen(g->path);
    if (ip->plen + (int)len >= POOL_MAX - 2) { sh_error(ip, "argument list too long"); g->fail = true; return; }
    memcpy(ip->pool + ip->plen, g->path, len);
    ip->plen += (int)len;
    if (!push_word(ip, wstart, false)) g->fail = true;
    g->count++;
}

/* Expand the rest of the pattern below g->path[0..plen). Only a component with a wildcard costs a level. */
static void glob_walk(struct glob *g, int plen, const char *pat, const char *pe, int depth)
{
    struct vdirent de;
    struct vstat st;
    const char *ce;
    for (;;) {
        while (pat < pe && *pat == '/') {
            if (plen >= VPATH_MAX - 1) { glob_fail(g, "wildcard: path too long"); return; }
            g->path[plen++] = '/';
            pat++;
        }
        g->path[plen] = 0;
        if (pat == pe) { if (!sh_lstat(g->path, &st)) glob_add(g); return; }
        bool wild = false;
        for (ce = pat; ce < pe && *ce != '/'; ce++) {
            if (*ce == QMARK && ce + 1 < pe) ce++;
            else if (is_glob_char(*ce)) wild = true;
        }
        if (wild) break;
        for (; pat < ce; pat++) {                           /* a plain component: append it */
            if (*pat == QMARK && pat + 1 < ce) pat++;
            if (plen >= VPATH_MAX - 1) { glob_fail(g, "wildcard: path too long"); return; }
            g->path[plen++] = *pat;
        }
    }
    if (depth >= GLOB_DEPTH) { glob_fail(g, "wildcard: too many path components with wildcards in one word"); return; }
    int fd = sh_opendir(plen ? g->path : ".");
    if (fd < 0) return;
    bool hidden = *pat == '.' || (*pat == QMARK && pat[1] == '.');
    while (!g->fail && vfs_readdir(fd, &de) > 0) {
        if (de.name[0] == '.' && (!hidden || !de.name[1] || (de.name[1] == '.' && !de.name[2]))) continue;
        if (!glob_match(pat, ce, de.name)) continue;
        size_t nl = strlen(de.name);
        if ((size_t)plen + nl >= VPATH_MAX - 1) { glob_fail(g, "wildcard: path too long"); break; }
        memcpy(g->path + plen, de.name, nl + 1);
        if (ce == pe) glob_add(g);
        else if (de.type == VT_DIR) glob_walk(g, plen + (int)nl, ce, pe, depth + 1);
    }
    vfs_close(fd);
}

/* Remove the quote marks from pool[from..plen) */
static void strip_marks(struct interp *ip, int from)
{
    int w = from;
    for (int r = from; r < ip->plen; r++) {
        if (ip->pool[r] == QMARK && r + 1 < ip->plen) r++;
        ip->pool[w++] = ip->pool[r];
    }
    ip->plen = w;
}

/* The word pool[wstart..plen) is a pattern: replace it by the names it matches, or keep it as it is typed
 * when nothing matches. Returns 0 after reporting an error. */
static int glob_word(struct interp *ip, int wstart)
{
    int len = ip->plen - wstart;
    struct glob *g = len < VPATH_MAX ? kmalloc(sizeof(*g)) : NULL;
    if (g) {
        g->ip = ip;
        g->count = 0;
        g->fail = false;
        memcpy(g->pat, ip->pool + wstart, (size_t)len);
        ip->plen = wstart;
        glob_walk(g, 0, g->pat, g->pat + len, 0);
        bool fail = g->fail;
        int count = g->count;
        if (!count && !fail) { memcpy(ip->pool + wstart, g->pat, (size_t)len); ip->plen = wstart + len; }
        char **v = ip->argv + ip->argc - count;             /* the filesystem does not list names in order */
        for (int i = 1; i < count && !fail; i++) {
            char *key = v[i];
            int j = i;
            while (j > 0 && strcmp(v[j - 1], key) > 0) { v[j] = v[j - 1]; j--; }
            v[j] = key;
        }
        kfree(g);
        if (fail) return 0;
        if (count) return 1;
    }
    strip_marks(ip, wstart);
    return push_word(ip, wstart, false);
}

/* ---- $(command) and `command`: run it with its output captured ---- */
struct capture {
    struct tty tty;
    int  n;
    bool over;
    char buf[SUBST_MAX];
};

static int  cap_getc(struct tty *t)  { return -1; }
static int  cap_avail(struct tty *t) { return 0; }
static void cap_write(struct tty *t, const char *s, int n)
{
    struct capture *c = t->priv;
    int room = SUBST_MAX - c->n;
    if (n > room) { n = room; c->over = true; }
    memcpy(c->buf + c->n, s, (size_t)n);
    c->n += n;
}

/* Runs [b, e) as commands of this shell (same variables and parameters). The caller frees the result.
 * NULL after an error message. */
static struct capture *run_subst(struct interp *ip, const char *b, const char *e)
{
    struct session *ss = ip->ss;
    size_t len = (size_t)(e - b);
    struct capture *c = kmalloc(sizeof(*c) + len + 1);
    if (!c) { sh_error(ip, "out of memory"); return NULL; }
    char *text = (char *)(c + 1);
    memcpy(text, b, len);
    text[len] = 0;
    memset(&c->tty, 0, sizeof(c->tty));
    c->n = 0;
    c->over = false;
    c->tty.getc = cap_getc;
    c->tty.avail = cap_avail;
    c->tty.write = cap_write;
    c->tty.priv = c;
    c->tty.term = ss->t->term ? ss->t->term : ss->t;       /* Ctrl-C still comes from the terminal */
    c->tty.err = tty_err(ss->t);
    struct tty *saved = ss->t;
    bool exiting = ss->exiting;
    ss->t = &c->tty;
    sh_exec_text(ss, text, ip->name0, ip->npp, ip->pp);
    ss->t = saved;
    ss->exiting = exiting;                                  /* "exit" inside ends only the substitution */
    if (c->over) {
        sh_message(saved, "-sh: command substitution: output too long (max %d bytes)", SUBST_MAX);
        ip->bad = true;
        kfree(c);
        return NULL;
    }
    return c;
}

/* Expand the word [p, we) and append the resulting word(s) to argv. Returns 0 after reporting an error. */
static int expand_word(struct interp *ip, const char *p, const char *we)
{
    if (ip->dry) {
        if (ip->argc >= ARGV_MAX) return sh_error(ip, "too many words in one command");
        ip->wassign[ip->argc] = false;
        ip->argv[ip->argc++] = (char *)"x";
        return 1;
    }
    const char *p0 = p;
    int wstart = ip->plen;
    bool started = false, dq = false, assign = false;
    for (const char *q = p; q < we && (is_alpha(*q) || (q > p && is_digit(*q))); q++)
        if (q + 1 < we && q[1] == '=') assign = true;
    bool only_at = (we - p0 == 2 && p0[0] == '$' && (p0[1] == '@' || p0[1] == '*')) ||
                   (we - p0 == 4 && !strncmp(p0, "\"$@\"", 4));
    bool glob = !assign && word_has_glob(p, we);
/* a character that must not act as a wildcard */
#define ADDQ(ch) do { char ch_ = (ch); if (glob && (is_glob_char(ch_) || ch_ == QMARK)) ADD(QMARK); ADD(ch_); } while (0)
    if (*p == '~' && (p + 1 == we || p[1] == '/')) {        /* ~ and ~/path: the home directory */
        for (const char *h = ip->ss->user.home; *h; h++) ADDQ(*h);
        started = true;
        p++;
    }
    while (p < we) {
        char c = *p;
        if (c == '\\') {
            if (p + 1 >= we) { p++; continue; }
            char n = p[1];
            if (n == '\n') { p += 2; continue; }
            started = true;
            if (dq && !strchr("\\\"$`", n)) { ADDQ('\\'); p++; continue; }
            ADDQ(n);
            p += 2;
        } else if (c == '\'' && !dq) {
            p++;
            while (p < we && *p != '\'') { ADDQ(*p); p++; }
            p++;
            started = true;
        } else if (c == '"') {
            dq = !dq;
            started = true;
            p++;
        } else if (c == '`' || (c == '$' && we - p >= 2 && p[1] == '(' && !(we - p >= 3 && p[2] == '('))) {
            const char *q = subst_end(p);
            if (!q || q > we) return sh_error(ip, "syntax error: command substitution is not closed");
            struct capture *cap = run_subst(ip, p + (c == '`' ? 1 : 2), q - 1);
            if (!cap) return 0;
            p = q;
            int n = cap->n;
            while (n && (cap->buf[n - 1] == '\n' || cap->buf[n - 1] == '\r')) n--;
            if (ip->plen + 2 * n + 2 >= POOL_MAX) { kfree(cap); return sh_error(ip, "argument list too long"); }
            for (int i = 0; i < n; i++) {
                char ch = cap->buf[i];
                if (!dq && !assign && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) {   /* unquoted: split into words */
                    if (ip->plen == wstart && !started) continue;
                    if (!push_word(ip, wstart, false)) { kfree(cap); return 0; }
                    wstart = ip->plen;
                    started = false;
                    continue;
                }
                if (glob && (is_glob_char(ch) || ch == QMARK)) ip->pool[ip->plen++] = QMARK;
                ip->pool[ip->plen++] = ch;
            }
            kfree(cap);
        } else if (c == '$') {
            const char *n = p + 1, *name = NULL;
            int len = 0;
            if (we - n >= 2 && n[0] == '(' && n[1] == '(') {
                const char *q = n + 2;
                int depth = 0;
                while (q + 1 < we && !(depth == 0 && q[0] == ')' && q[1] == ')')) {
                    if (*q == '(') depth++;
                    else if (*q == ')') depth--;
                    q++;
                }
                long val;
                const char *why = q + 1 >= we ? "arithmetic syntax error in $(( ))" : arith_eval(ip, n + 2, q, &val);
                if (why) return sh_error(ip, why);
                char num[16];
                ksnprintf(num, sizeof(num), "%d", (int)val);
                for (const char *d = num; *d; d++) ADD(*d);
                started = true;
                p = q + 2;
                continue;
            }
            if (n < we && *n == '{') {
                const char *close = n + 1;
                while (close < we && *close != '}') close++;
                if (close >= we) return sh_error(ip, "bad substitution: missing }");
                name = n + 1;
                len = (int)(close - name);
                if (!(len == 1 && strchr("?#@*0123456789", *name)) && !valid_name(name, len))
                    return sh_error(ip, "bad substitution");
                p = close + 1;
            } else if (n < we && is_alpha(*n)) {
                const char *q = n;
                while (q < we && (is_alpha(*q) || is_digit(*q))) q++;
                name = n; len = (int)(q - n);
                p = q;
            } else if (n < we && strchr("?#@*0123456789", *n)) {
                name = n; len = 1;
                p = n + 1;
            } else {
                ADD('$');
                p++;
                started = true;
                continue;
            }
            if (len == 1 && (name[0] == '@' || name[0] == '*')) {
                for (int i = 0; i < ip->npp; i++) {
                    if (i && !push_word(ip, wstart, false)) return 0;
                    if (i) wstart = ip->plen;
                    for (const char *s = ip->pp[i]; *s; s++) ADDQ(*s);
                    started = true;
                }
            } else {
                const char *v = var_value(ip, name, len);
                for (; *v; v++) ADDQ(*v);
            }
        } else {
            ADD(c);
            started = true;
            p++;
        }
    }
#undef ADDQ
    if (only_at && ip->npp == 0) { ip->plen = wstart; return 1; }
    if (glob && ip->plen > wstart) return glob_word(ip, wstart);
    if (started || ip->plen > wstart) return push_word(ip, wstart, assign);
    return 1;
}

/* Parse "cmd args | cmd args > file" into stages */
static int parse_pipeline(struct interp *ip, const char *p, const char *e)
{
    const char *ws, *we;
    ip->plen = ip->argc = 0;
    ip->out = ip->in = ip->errf = NULL;
    ip->append = ip->err_append = ip->err_to_out = ip->out_to_err = false;
    ip->nstage = 1;
    struct stage_def *sd = &ip->stage[0];
    sd->first = 0;
    for (;;) {
        int tk = lex(ip, &p, e, &ws, &we);
        if (tk == K_WORD) {
            if (!expand_word(ip, ws, we)) return 0;
        } else if (tk == K_PIPE) {
            if (ip->argc == sd->first) return syntax_near(ip, "|");
            if (ip->out || ip->out_to_err) return sh_error(ip, "syntax error: '>' belongs to the last command of a pipeline");
            if (ip->nstage == MAX_STAGES) {
                if (!ip->bad) sh_message(ip->ss->t, "-sh: too many pipe stages (max %d)", MAX_STAGES);
                ip->bad = true;
                return 0;
            }
            sd->argc = ip->argc - sd->first;
            sd = &ip->stage[ip->nstage++];
            sd->first = ip->argc;
        } else if (tk == K_GT || tk == K_GTGT || tk == K_LT || tk == K_ERR || tk == K_ERRAPP) {
            const char *ws2, *we2;
            int t2 = lex(ip, &p, e, &ws2, &we2);
            if (t2 != K_WORD) return syntax_near(ip, t2 == K_END ? "newline" : t2 == K_PIPE ? "|" : tk == K_LT ? "<" : ">");
            if (tk == K_LT && ip->nstage > 1) return sh_error(ip, "syntax error: '<' belongs to the first command of a pipeline");
            int before = ip->argc;
            if (!expand_word(ip, ws2, we2)) return 0;
            if (ip->argc != before + 1) { ip->argc = before; return sh_error(ip, "ambiguous redirect"); }
            char *file = ip->argv[--ip->argc];
            if (tk == K_LT) ip->in = file;
            else if (tk == K_ERR || tk == K_ERRAPP) { ip->errf = file; ip->err_append = tk == K_ERRAPP; ip->err_to_out = false; }
            else { ip->out = file; ip->append = tk == K_GTGT; ip->out_to_err = false; }
        } else if (tk == K_ERR2OUT) {
            ip->err_to_out = true;
            ip->errf = NULL;
        } else if (tk == K_OUT2ERR) {
            ip->out_to_err = true;
            ip->out = NULL;
        } else if (tk == K_NOP) {
        } else if (tk == K_BAD) {
            return syntax_near(ip, "&");
        } else if (tk == K_END) {
            sd->argc = ip->argc - sd->first;
            if (!sd->argc && !(ip->nstage == 1 && (ip->out || ip->in || ip->errf))) return sh_error(ip, "syntax error: empty command");
            return 1;
        } else {
            return syntax_near(ip, tk == K_AND ? "&&" : "||");
        }
    }
}

/* ---- parameters, scripts ---- */
static void free_text(char **p) { kfree(*p); }
static bool set_params(struct interp *ip, int argc, char **argv)
{
    /* a copy first: the words may lie in ppbuf itself */
    char *tmp __attribute__((cleanup(free_text))) = kmalloc(PARAM_BUF);
    if (!tmp) { sh_message(ip->ss->t, "-sh: out of memory"); return false; }
    int used = 0, n = 0;
    for (int i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]) + 1;
        if (i >= MAX_PARAMS || used + (int)len > PARAM_BUF) {
            sh_message(ip->ss->t, "-sh: too many or too long arguments (max %d, %d bytes)", MAX_PARAMS, PARAM_BUF);
            return false;
        }
        memcpy(tmp + used, argv[i], len);
        used += (int)len;
        n++;
    }
    memcpy(ip->ppbuf, tmp, (size_t)used);
    int off = 0;
    for (int i = 0; i < n; i++) {
        ip->pp[i] = ip->ppbuf + off;
        off += (int)strlen(ip->pp[i]) + 1;
    }
    ip->npp = n;
    return true;
}

static char *read_script(struct tty *t, const char *path)
{
    struct vstat st;
    int r = sh_stat(path, &st);
    if (r) { sh_message(t, "-sh: %s: %s", path, vfs_strerror(r)); return NULL; }
    if (st.type == VT_DIR) { sh_message(t, "-sh: %s: Is a directory", path); return NULL; }
    if (st.size > SCRIPT_MAX) { sh_message(t, "-sh: %s: script too large (max %d bytes)", path, SCRIPT_MAX); return NULL; }
    int cap = st.size ? (int)st.size : 512;
    char *buf = kmalloc((size_t)cap + 1);
    if (!buf) { sh_message(t, "-sh: out of memory"); return NULL; }
    int fd = sh_open(path, VO_READ), len = 0;
    if (fd < 0) { sh_message(t, "-sh: %s: %s", path, vfs_strerror(fd)); kfree(buf); return NULL; }
    int n;
    while (len < cap && (n = vfs_read(fd, buf + len, (uint32_t)(cap - len))) > 0) len += n;
    vfs_close(fd);
    buf[len] = 0;
    return buf;
}

/* ---- redirection: a tty in front of the real one whose input, output or errors are files ---- */
struct redir {
    struct tty tty;
    struct tty *orig;
    int  fd;                    /* output file, or -1: output passes through */
    int  infd;                  /* input file, or -1: input passes through */
    bool to_err;                /* ">&2" */
    volatile uint8_t failed;    /* output was lost: said once, the rest is dropped and the command is told to stop */
};

struct redirs { struct redir w, e; };

static int redir_getc(struct tty *t)
{
    struct redir *r = t->priv;
    uint8_t c;
    if (r->infd < 0) return tty_getc(r->orig);
    return vfs_read(r->infd, &c, 1) == 1 ? c : -1;
}

static int redir_avail(struct tty *t)
{
    struct redir *r = t->priv;
    return r->infd >= 0 ? 1 : r->orig->avail ? r->orig->avail(r->orig) : 0;
}

static int redir_read(struct tty *t, void *buf, int n)
{
    struct redir *r = t->priv;
    if (r->infd < 0) return shell_stdin_read(r->orig, buf, n);
    int got = vfs_read(r->infd, buf, (uint32_t)n);
    return got > 0 ? got : 0;
}

static bool redir_input_ended(struct tty *t)
{
    struct redir *r = t->priv;
    return r->infd < 0 && r->orig->input_ended(r->orig);    /* a file never leaves a reader waiting */
}

/* Output to a file was lost: say why, once. redir_done() turns it into the status of the command. */
static void redir_fail(struct redir *r, const char *why)
{
    if (r->failed) return;
    r->failed = 1;
    sh_message(r->orig, "-sh: write error: %s", why);
}

static void redir_write(struct tty *t, const char *s, int n)
{
    struct redir *r = t->priv;
    if (r->to_err && t->err) { t->err->write(t->err, s, n); return; }
    if (r->fd < 0) { r->orig->write(r->orig, s, n); return; }
    if (r->failed) return;
    int w = vfs_write(r->fd, s, (uint32_t)n);
    if (w != n) redir_fail(r, w < 0 ? vfs_strerror(w) : "No space left on device");
}

bool sh_output_is_file(struct tty *t)
{
    return t && t->write == redir_write && ((struct redir *)t->priv)->fd >= 0;
}

static void redir_init(struct redir *r, struct tty *base)
{
    memset(r, 0, sizeof(*r));
    r->orig = base;
    r->fd = r->infd = -1;
    r->tty.getc = redir_getc;
    r->tty.avail = redir_avail;
    r->tty.write = redir_write;
    r->tty.priv = r;
    r->tty.term = base->term ? base->term : base;
    r->tty.pipe = base->pipe;
    r->tty.gone = base->gone;
    r->tty.input_ended = base->input_ended ? redir_input_ended : NULL;
}

/* Close one output file. False if output was lost: a write failed, or the close did, which is when the
 * filesystem writes what it still holds back. */
static bool redir_close(struct redir *r)
{
    if (r->fd >= 0) {
        int err = vfs_close(r->fd);
        if (err < 0) redir_fail(r, vfs_strerror(err));
        r->fd = -1;
    }
    return !r->failed;
}

/* Close the files of the redirections. False if output to one of them was lost. */
static bool redir_done(struct redirs *rs)
{
    bool out_ok = redir_close(&rs->w), err_ok = redir_close(&rs->e);
    if (rs->w.infd >= 0) vfs_close(rs->w.infd);
    rs->w.infd = -1;
    return out_ok && err_ok;
}

static int open_out(struct tty *t, const char *path, bool append)
{
    int fd = sh_open(path, VO_WRITE | VO_CREAT | (append ? VO_APPEND : VO_TRUNC));
    if (fd < 0) sh_message(t, "-sh: %s: %s", path, vfs_strerror(fd));
    return fd;
}

/* The tty a command with the parsed redirections runs on: base itself when there are none.
 * NULL after an error message. Call redir_done() afterwards. */
static struct tty *redir_setup(struct interp *ip, struct redirs *rs, struct tty *base)
{
    memset(rs, 0, sizeof(*rs));
    rs->w.fd = rs->w.infd = rs->e.fd = -1;
    if (!ip->out && !ip->in && !ip->errf && !ip->err_to_out && !ip->out_to_err) return base;
    struct redir *w = &rs->w, *e = &rs->e;
    struct tty *et = tty_err(base);
    redir_init(w, base);
    if (ip->errf) {
        redir_init(e, base);
        e->fd = open_out(base, ip->errf, ip->err_append);
        if (e->fd < 0) return NULL;
        e->tty.gone = NULL;
        et = &e->tty;
    }
    if (ip->in) {
        struct vstat st;
        int r = sh_stat(ip->in, &st);
        if (!r && st.type == VT_DIR) r = VE_ISDIR;
        if (!r) { w->infd = sh_open(ip->in, VO_READ); r = w->infd < 0 ? w->infd : 0; }
        if (r) { w->infd = -1; sh_message(base, "-sh: %s: %s", ip->in, vfs_strerror(r)); redir_done(rs); return NULL; }
        w->tty.pipe = 1;                        /* commands read it like piped data */
    }
    if (ip->out) {
        w->fd = open_out(base, ip->out, ip->append);
        if (w->fd < 0) { redir_done(rs); return NULL; }
        w->tty.gone = &w->failed;
    }
    if (w->infd >= 0 || base->read) w->tty.read = redir_read;
    w->to_err = ip->out_to_err;
    w->tty.err = ip->err_to_out ? NULL : et;
    return &w->tty;
}

/* ---- builtins that need the interpreter ---- */
struct builtin {
    const char *name;
    int (*fn)(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe);
};

static int print_vars(struct interp *ip, struct tty *t)
{
    static const char *const presets[] = { "USER", "HOME", "PWD", "HOSTNAME", "PATH" };
    for (int i = 0; i < 5; i++)
        if (!find_var(ip->ss, presets[i], (int)strlen(presets[i])))
            tprintf(t, "%s=%s\n", presets[i], var_value(ip, presets[i], (int)strlen(presets[i])));
    for (int i = 0; i < MAX_VARS; i++)
        if (ip->ss->vars[i].name[0]) tprintf(t, "%s=%s\n", ip->ss->vars[i].name, ip->ss->vars[i].val);
    return 0;
}

static int bi_colon(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe) { return 0; }

static int bi_exit(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    int n = argc > 1 ? atoi(argv[1]) : ip->ss->status;
    if (!in_pipe) ip->ss->exiting = true;
    return n & 255;
}

static int bi_loopctl(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    bool cont = argv[0][0] == 'c';
    int k = ip->nfr - 1;
    while (k >= 0 && ip->fr[k].kind == F_IF) k--;
    if (in_pipe || k < 0) { sh_message(t, "-sh: %s: only meaningful in a loop", argv[0]); return 1; }
    for (int i = k; i < ip->nfr; i++) ip->fr[i].halt = true;
    ip->fr[k].brk = !cont;
    return 0;
}

static int bi_export(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    int rc = 0;
    if (argc == 1) return print_vars(ip, t);
    for (int i = 1; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        int len = eq ? (int)(eq - argv[i]) : (int)strlen(argv[i]);
        if (!eq && !valid_name(argv[i], len)) { sh_message(t, "-sh: export: `%s': not a valid identifier", argv[i]); rc = 1; continue; }
        struct var *v = find_var(ip->ss, argv[i], len);
        /* "export PWD" makes no variable: it would keep this folder's name after a cd */
        if (eq || (!v && !(len == 3 && !strncmp(argv[i], "PWD", 3)))) {
            const char *val = eq ? eq + 1 : var_value(ip, argv[i], len);     /* "export PATH" keeps its value */
            if (set_var(ip->ss, argv[i], len, val)) { rc = 1; continue; }
            v = find_var(ip->ss, argv[i], len);
        }
        if (v) v->exported = true;
    }
    return rc;
}

static int bi_unset(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    for (int i = 1; i < argc; i++) {
        struct var *v = find_var(ip->ss, argv[i], (int)strlen(argv[i]));
        if (v) v->name[0] = 0;
    }
    return 0;
}

static int bi_set(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    if (argc == 1) return print_vars(ip, t);
    if (!strcmp(argv[1], "--")) return set_params(ip, argc - 2, argv + 2) ? 0 : 1;
    sh_message(t, "-sh: set: only `set' and `set -- args' are supported");
    return 2;
}

static int bi_shift(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    int n = argc > 1 ? atoi(argv[1]) : 1;
    if (n < 0 || n > ip->npp) { sh_message(t, "-sh: shift: shift count out of range"); return 1; }
    for (int i = 0; i + n < ip->npp; i++) ip->pp[i] = ip->pp[i + n];
    ip->npp -= n;
    return 0;
}

static int bi_read(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    char *line __attribute__((cleanup(free_text))) = NULL;
    int len = 0;
    if (argc < 2) { tputs(t, "usage: read NAME...\n"); return 2; }
    if (!(line = kmalloc(LINE_MAX))) { sh_message(t, "-sh: out of memory"); return 1; }
    if (t->pipe) {
        bool got = false, too_long = false;
        for (;;) {
            int c = tty_getc(t);
            if (c < 0) break;
            got = true;
            if (c == '\n') break;
            if (c == '\r') continue;
            if (len < LINE_MAX - 1) line[len++] = (char)c;
            else too_long = true;                       /* read on to the end of the line, then say so */
        }
        if (!got) return 1;
        if (too_long) { sh_message(t, "-sh: read: line too long (max %d characters)", LINE_MAX - 1); return 1; }
        line[len] = 0;
    } else {
        if (current_task->flags & TF_BG) return 1;         /* no terminal input in the background */
        if (shell_read_line(t->term ? t->term : t, line, LINE_MAX, true) < 0) return 1;
    }
    char *s = line;
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        while (*s == ' ' || *s == '\t') s++;
        char *w = s;
        if (i + 1 < argc) { while (*s && *s != ' ' && *s != '\t') s++; }
        else { s += strlen(s); while (s > w && (s[-1] == ' ' || s[-1] == '\t')) s--; }
        char save = *s;
        *s = 0;
        rc |= set_var(ip->ss, argv[i], (int)strlen(argv[i]), w);
        *s = save;
        if (*s) s++;
    }
    return rc;
}

static int bi_dot(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    if (argc < 2) { tprintf(t, "usage: %s file [args]\n", argv[0]); return 2; }
    char *text = read_script(t, argv[1]);
    if (!text) return 1;
    char *inherit[MAX_PARAMS];
    int n = argc - 2;
    char **params = argv + 2;
    if (!n) { n = ip->npp; memcpy(inherit, ip->pp, sizeof(char *) * (size_t)n); params = inherit; }
    int st = sh_exec_text(ip->ss, text, argv[1], n, params);
    kfree(text);
    return st;
}

static int run_sh(struct interp *ip, struct tty *t, int argc, char **argv)
{
    bool cmd = argc > 2 && !strcmp(argv[1], "-c");
    if (argc == 1 && t->pipe == 1) {                       /* "cat script | sh": the script comes from the pipe */
        char *text = kmalloc(SCRIPT_MAX + 1);
        if (!text) { sh_message(t, "-sh: out of memory"); return 1; }
        int n = 0, r;
        while (n < SCRIPT_MAX && (r = shell_stdin_read(t, text + n, SCRIPT_MAX - n)) > 0) n += r;
        text[n] = 0;
        struct session *ns = kmalloc(sizeof(*ns));
        int st = 1;
        if (ns && ip->ss->depth < MAX_SRC_DEPTH) {
            sh_session_init(ns, t, false);
            inherit_vars(ns, ip->ss);
            ns->depth = ip->ss->depth;                     /* sh_exec_text counts the new level */
            st = sh_exec_text(ns, text, "sh", 0, NULL);
        }
        kfree(ns);
        kfree(text);
        return st;
    }
    if (argc < 2 || (cmd && argc < 3)) { tputs(t, "usage: sh file [args]   or   sh -c 'commands'\n"); return 2; }
    if (ip->ss->depth >= MAX_SRC_DEPTH) { sh_message(t, "-sh: scripts nested too deeply (max %d)", MAX_SRC_DEPTH); return 1; }
    char *text = cmd ? NULL : read_script(t, argv[1]);
    if (!cmd && !text) return 1;
    struct session *ns = kmalloc(sizeof(*ns));              /* a script of its own: its variables are its own */
    if (!ns) { sh_message(t, "-sh: out of memory"); kfree(text); return 1; }
    sh_session_init(ns, t, ip->ss->interactive);          /* Ctrl-C reaches it too */
    inherit_vars(ns, ip->ss);
    ns->depth = ip->ss->depth;                              /* sh_exec_text counts the new level */
    int skip = cmd ? 3 : 2;
    int st = sh_exec_text(ns, cmd ? argv[2] : text, cmd ? "sh" : argv[1], argc - skip, argv + skip);
    kfree(ns);
    kfree(text);
    return st;
}

/* A shell of its own that runs a script or "-c" commands is not the interactive session: no developer mark */
static int bi_sh(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    uint16_t dev = current_task->dev_uid;
    current_task->dev_uid = 0;
    int st = run_sh(ip, t, argc, argv);
    current_task->dev_uid = dev;
    return st;
}

static int bi_history(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    if (argc == 2 && !strcmp(argv[1], "-c")) sh_clear_history(ip->ss);
    else if (argc == 1) sh_print_history(ip->ss, t);
    else { sh_message(t, "usage: history [-c]"); return 2; }
    return 0;
}

/* time cmd [args]: run one command and report how long it took (for a pipeline: time sh -c 'a | b') */
static int bi_time(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    uint64_t t0 = platform_time_us();
    int st = argc > 1 ? sh_exec_argv(ip, t, argc - 1, argv + 1, in_pipe) : 0;
    uint64_t ms = (platform_time_us() - t0) / 1000;
    sh_message(t, "real %um%u.%03us", (unsigned)(ms / 60000), (unsigned)(ms / 1000 % 60), (unsigned)(ms % 1000));
    return st;
}

/* "90", "1.5s", "2m", "1h": milliseconds; false if it is not a duration or longer than 24 days */
static bool parse_duration(const char *s, uint32_t *ms)
{
    uint64_t whole = 0, part = 0, scale = 1000;
    int digits = 0;
    for (; *s >= '0' && *s <= '9' && whole < 100000000; s++, digits++) whole = whole * 10 + (uint32_t)(*s - '0');
    if (*s == '.')
        for (s++; *s >= '0' && *s <= '9'; s++, digits++)
            if (scale >= 10) part += (uint32_t)(*s - '0') * (scale /= 10);
    uint64_t unit = *s == 'm' ? 60 : *s == 'h' ? 3600 : *s == 'd' ? 86400 : 1;
    if (*s && strchr("smhd", *s)) s++;
    uint64_t total = (whole * 1000 + part) * unit;
    *ms = (uint32_t)total;
    return digits && !*s && total <= 0x7FFFFFFF;
}

/* timeout duration command [args]: the command, builtin or not, is ended when the time has passed */
static int bi_timeout(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    uint32_t ms;
    if (argc < 3 || !parse_duration(argv[1], &ms)) { sh_message(t, "usage: timeout duration[smhd] command [args]"); return 125; }
    return sh_run_timed(ip, t, t->pipe == 1 ? t : NULL, argc - 2, argv + 2, ms);
}

static void check_intr(struct interp *ip);

/* watch [-n seconds] command [args]: run it again and again on a cleared screen until Ctrl-C */
static int bi_watch(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    uint32_t ms = 2000;
    int first = 1;
    if (argc > 2 && !strcmp(argv[1], "-n")) {
        if (!parse_duration(argv[2], &ms) || ms < 100) { sh_message(t, "-sh: watch: invalid interval: '%s'", argv[2]); return 1; }
        first = 3;
    }
    if (first >= argc) { sh_message(t, "usage: watch [-n seconds] command [args]"); return 1; }
    if (!ip->ss->interactive || in_pipe) { sh_message(t, "-sh: watch: only at the prompt"); return 1; }
    while (!ip->ss->intr) {
        tputs(t, "\x1b[H\x1b[2J");
        tprintf(t, "Every %u.%us:", (unsigned)(ms / 1000), (unsigned)(ms % 1000 / 100));
        for (int i = first; i < argc; i++) tprintf(t, " %s", argv[i]);
        tputs(t, "\n\n");
        if (sh_run_timed(ip, t, NULL, argc - first, argv + first, 0) == 130) return 130;
        for (uint32_t waited = 0; waited < ms && !ip->ss->intr; waited += 100) {
            task_sleep(100);
            check_intr(ip);
        }
    }
    return 130;
}

static int bi_env(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    if (argc > 1) { sh_message(t, "-sh: env: only `env' without arguments is supported"); return 2; }
    return print_vars(ip, t);
}

/* xargs [-n N] [cmd [args]]: run cmd with the words of the input appended, N (default: as many as fit) at a time */
#define XARGS_ARGS 64
#define XARGS_POOL 2048

static int bi_xargs(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    uint32_t per = XARGS_ARGS;
    int first = 1, st = 0;
    static char *const echo[] = { (char *)"echo" };
    if (argc > 2 && !strcmp(argv[1], "-n")) {
        if (!parse_u32(argv[2], &per) || !per) { sh_message(t, "-sh: xargs: invalid number: '%s'", argv[2]); return 2; }
        first = 3;
    } else if (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
        sh_message(t, "usage: xargs [-n N] [command [args]]");
        return 2;
    }
    char **base = first < argc ? argv + first : (char **)echo;
    int nbase = first < argc ? argc - first : 1;
    if (nbase >= XARGS_ARGS) { sh_message(t, "-sh: xargs: too many arguments"); return 2; }
    if (per > (uint32_t)(XARGS_ARGS - nbase)) per = (uint32_t)(XARGS_ARGS - nbase);
    struct cin in;
    if (cin_open(&in, t, "xargs", NULL)) return 1;
    char **av = kmalloc(XARGS_ARGS * sizeof(char *) + XARGS_POOL);
    if (!av) { cin_close(&in); sh_message(t, "-sh: xargs: out of memory"); return 1; }
    char *pool = (char *)(av + XARGS_ARGS);
    memcpy(av, base, (size_t)nbase * sizeof(char *));
    int n = nbase, used = 0, wstart = 0;
    bool inword = false, end = false;
    while (!end && !ip->ss->intr) {
        if (in.pos == in.n && cin_fill(&in) <= 0) end = true;
        int c = end ? ' ' : (uint8_t)in.buf[in.pos++];
        bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r';
        if (!space) {
            if (!inword) { wstart = used; inword = true; }
            if (used >= XARGS_POOL - 1) { sh_message(t, "-sh: xargs: argument too long"); st = 1; break; }
            pool[used++] = (char)c;
            continue;
        }
        if (inword) {
            pool[used++] = 0;
            av[n++] = pool + wstart;
            inword = false;
        }
        /* run when the batch is full, when the next word might not fit, or at the end of the input */
        if (n > nbase && (end || n - nbase == (int)per || used > XARGS_POOL - 256)) {
            int r = sh_exec_argv(ip, t, n, av, in_pipe);
            if (r) st = r == 127 || r == 126 || r == ST_INTR ? r : 123;
            if (r == 127 || r == 126 || r == ST_INTR) break;
            if (t->gone && *t->gone) break;         /* nobody reads the output any more, or it is lost */
            n = nbase;
            used = 0;
        }
    }
    kfree(av);
    cin_close(&in);
    return st;
}

static const struct builtin builtins[] = {
    { ":", bi_colon }, { "exit", bi_exit }, { "logout", bi_exit }, { "break", bi_loopctl }, { "continue", bi_loopctl },
    { "export", bi_export }, { "unset", bi_unset }, { "set", bi_set }, { "shift", bi_shift }, { "read", bi_read },
    { ".", bi_dot }, { "source", bi_dot }, { "sh", bi_sh }, { "history", bi_history }, { "env", bi_env },
    { "time", bi_time }, { "timeout", bi_timeout }, { "watch", bi_watch }, { "xargs", bi_xargs }, { NULL, NULL }
};

static bool is_builtin(const char *name)
{
    for (const struct builtin *b = builtins; b->name; b++)
        if (!strcmp(b->name, name)) return true;
    return false;
}

bool shell_is_builtin(const char *name) { return is_builtin(name); }

/* Run one command: an interpreter builtin, a command function, a built-in app or a program */
int sh_exec_argv(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe)
{
    for (const struct builtin *b = builtins; b->name; b++)
        if (!strcmp(b->name, argv[0])) return b->fn(ip, t, argc, argv, in_pipe);
    const struct cmd *c = shell_find_cmd(argv[0]);
    struct pkg_cmd prog;
    if (!c && proc_cmd_lookup(argv[0], &prog)) c = &prog.cmd;    /* a program: system app, installed app or ELF file */
    if (!c) { sh_message(t, "-sh: %s: command not found", argv[0]); return 127; }
    if ((c->flags & CMD_ROOT) && current_task->uid) { sh_message(t, "-sh: %s: Permission denied", argv[0]); return 126; }
    /* In the foreground an app gets a task of its own behind a small keyboard buffer (app_run). A program in
     * a pipeline runs in the stage's task instead, directly on the pipe: its input and output are data, to be
     * passed byte for byte, and the pipeline itself ends its stages on Ctrl-C. */
    bool direct = (current_task->flags & TF_BG) || (in_pipe && (c->flags & CMD_PROCESS));
    char **env = (c->flags & CMD_PROCESS) ? make_env(ip->ss) : NULL;
    char **outer = current_task->envp;
    current_task->envp = env;               /* app_run() takes a copy, a program run in this task reads it */
    int r = c->fn ? c->fn(t, argc, argv) : direct ? app_call(c, t, argc, argv) : app_run(c, t, argc, argv);
    current_task->envp = outer;
    kfree(env);
    if (r == -2) { sh_message(t, "usage: %s %s", c->name, c->usage); return 2; }
    return r == 0 ? 0 : (r > 0 && r < 256) ? r : 1;
}

/* The kernel stack a pipeline stage needs for this command word. A program runs in the stage's own task, and so
 * does whatever a builtin that runs other commands starts: both get the size a process needs. A command from the
 * tables runs on its own stack ("su" needs a shell's), never less than the usual 8 KB (an app gets a task of its
 * own from app_run). */
uint32_t sh_stage_stack(const char *word)
{
    for (const struct builtin *b = builtins; b->name; b++)
        if (!strcmp(b->name, word))
            return b->fn == bi_time || b->fn == bi_xargs || b->fn == bi_sh || b->fn == bi_dot ? PROC_KSTACK : 8192;
    const struct cmd *c = shell_find_cmd(word);
    if (c) return c->stack > 8192 ? c->stack : 8192;
    struct pkg_cmd prog;
    if (!proc_cmd_lookup(word, &prog)) return 8192;
    return (prog.cmd.flags & CMD_PROCESS) && prog.cmd.stack > 8192 ? prog.cmd.stack : 8192;
}

/* ---- running pipelines and lists ---- */
/* "NAME=value command": the variables are exported for this command and put back after it */
static int run_with_vars(struct interp *ip, struct tty *t, int n)
{
    struct session *ss = ip->ss;
    struct var *before = kcalloc((size_t)n, sizeof(*before));       /* name[0] == 0: was not set */
    if (!before) { sh_message(t, "-sh: out of memory"); return 1; }
    int done = 0, st = 0;
    for (; done < n; done++) {
        char *eq = strchr(ip->argv[done], '=');
        int len = (int)(eq - ip->argv[done]);
        struct var *v = find_var(ss, ip->argv[done], len);
        if (v) before[done] = *v;
        if (set_var(ss, ip->argv[done], len, eq + 1)) { st = 1; break; }
        find_var(ss, ip->argv[done], len)->exported = true;
    }
    if (done == n) st = sh_exec_argv(ip, t, ip->argc - n, ip->argv + n, false);
    for (int i = done - 1; i >= 0; i--) {
        char *eq = strchr(ip->argv[i], '=');
        struct var *v = find_var(ss, ip->argv[i], (int)(eq - ip->argv[i]));
        if (!v) continue;                                           /* the command unset it */
        if (before[i].name[0]) *v = before[i];
        else v->name[0] = 0;
    }
    kfree(before);
    return st;
}

static int run_single(struct interp *ip, struct tty *t)
{
    int n = 0, st = 0;
    while (n < ip->argc && ip->wassign[n]) n++;             /* NAME=value words in front */
    if (n == ip->argc)                                      /* no command: they stay, in this shell */
        for (int i = 0; i < n; i++) {
            char *eq = strchr(ip->argv[i], '=');
            if (set_var(ip->ss, ip->argv[i], (int)(eq - ip->argv[i]), eq + 1)) return 1;
        }
    struct redirs rs;
    t = redir_setup(ip, &rs, t);
    if (!t) return 1;
    if (n < ip->argc) st = n ? run_with_vars(ip, t, n) : sh_exec_argv(ip, t, ip->argc, ip->argv, false);
    if (!redir_done(&rs) && !st) st = 1;                    /* the command did not see that its output was lost */
    return st;
}

static int run_pipeline(struct interp *ip, const char *p, const char *e)
{
    if (!parse_pipeline(ip, p, e)) {
        if (!ip->dry) ip->bad = false;                      /* a runtime error: the command fails, the script goes on */
        return 2;
    }
    if (ip->dry) return 0;
    if (ip->nstage == 1) return run_single(ip, ip->ss->t);
    struct redirs rs;
    struct tty *t = redir_setup(ip, &rs, ip->ss->t);
    if (!t) return 1;
    int st = sh_run_pipeline(ip, t, ip->in || t->pipe == 1 ? t : NULL);   /* "< file" or piped input */
    if (!redir_done(&rs) && !st) st = 1;
    return st;
}

/* Ctrl-C typed while a script or loop runs in an interactive shell */
static void check_intr(struct interp *ip)
{
    struct session *ss = ip->ss;
    if (!ss->interactive || ss->t->pipe || (current_task->flags & TF_BG)) return;   /* a pipe is data, not keys */
    struct tty *term = ss->t->term ? ss->t->term : ss->t;
    while (term->avail && term->avail(term) > 0) {
        int c = tty_getc(term);
        if (c == 0x03 || c < 0) { tputs(term, "^C\n"); ss->intr = true; ss->status = 130; return; }
    }
}

static int run_list(struct interp *ip, const char *p, const char *e, bool bg)
{
    struct session *ss = ip->ss;
    if (bg && !ip->dry) {
        ss->status = sh_spawn_job(ss, p, (int)(e - p), ss->t);
        last_status[current_task - tasks] = (uint8_t)ss->status;
        return ss->status;
    }
    int status = ss->status, op = K_END;
    const char *cur = p;
    for (;;) {
        const char *q = cur, *ws, *we, *seg_end = e;
        int tk;
        for (;;) {
            const char *before = skip_blank(q);
            tk = lex(ip, &q, e, &ws, &we);
            if (tk == K_AND || tk == K_OR) { seg_end = before; break; }
            if (tk == K_END) break;
        }
        bool run = op == K_END || (op == K_AND ? status == 0 : status != 0);
        if (ip->dry || run) {
            status = run_pipeline(ip, cur, seg_end);
            if (ip->bad) return 2;
            if (!ip->dry) {
                ss->status = status;
                if (status == 130) ss->intr = true;
            }
        }
        if (tk == K_END || ss->intr || ss->exiting) break;
        op = tk;
        cur = q;
        if (skip_blank(cur) >= e) { sh_error(ip, "syntax error: command expected after && or ||"); return 2; }
    }
    last_status[current_task - tasks] = (uint8_t)ss->status;
    return status;
}

/* ---- blocks ---- */
enum { KW_NONE, KW_IF, KW_THEN, KW_ELIF, KW_ELSE, KW_FI, KW_WHILE, KW_UNTIL, KW_DO, KW_DONE, KW_FOR };
static const struct { const char *s; int k; } keywords[] = {
    { "if", KW_IF }, { "then", KW_THEN }, { "elif", KW_ELIF }, { "else", KW_ELSE }, { "fi", KW_FI },
    { "while", KW_WHILE }, { "until", KW_UNTIL }, { "do", KW_DO }, { "done", KW_DONE }, { "for", KW_FOR }, { NULL, 0 }
};

static int peek_keyword(struct interp *ip, const char *p, const char **after)
{
    const char *e = scan_word(ip, p);
    size_t n = (size_t)(e - p);
    for (int i = 0; keywords[i].s; i++)
        if (!strncmp(p, keywords[i].s, n) && !keywords[i].s[n]) { *after = e; return keywords[i].k; }
    return KW_NONE;
}

static bool exec_now(struct interp *ip)
{
    if (!ip->nfr) return !ip->dry;
    const struct frame *f = &ip->fr[ip->nfr - 1];
    return f->live && f->on && !f->halt;
}

static struct frame *push_frame(struct interp *ip, int kind)
{
    if (ip->nfr == MAX_FRAMES) {
        if (!ip->bad) sh_message(ip->ss->t, "-sh: blocks nested too deeply (max %d)", MAX_FRAMES);
        ip->bad = true;
        return NULL;
    }
    bool live = exec_now(ip);
    struct frame *f = &ip->fr[ip->nfr++];
    memset(f, 0, sizeof(*f));
    f->kind = (uint8_t)kind;
    f->live = live;
    return f;
}

static const char *unexpected(struct interp *ip, const char *word)
{
    syntax_near(ip, word);
    return NULL;
}

static bool for_set(struct interp *ip, struct frame *f)
{
    const char *item = f->items + f->pos;
    f->pos = (uint16_t)(f->pos + strlen(item) + 1);
    f->idx++;
    return set_var(ip->ss, f->var, (int)strlen(f->var), item) == 0;
}

static const char *kw_for(struct interp *ip, const char *p)
{
    p = skip_blank(p);
    const char *name_end = scan_word(ip, p);
    if (!valid_name(p, (int)(name_end - p))) { sh_error(ip, "syntax error: `for' needs a variable name"); return NULL; }
    struct frame *f = push_frame(ip, F_FOR);
    if (!f) return NULL;
    memcpy(f->var, p, (size_t)(name_end - p));
    f->st = S_HEAD;
    const char *q = skip_blank(name_end), *w = scan_word(ip, q);
    bool has_in = w - q == 2 && !strncmp(q, "in", 2);
    if (has_in) q = w;
    const char *e = find_list_end(ip, q);
    if (!has_in && skip_blank(q) != e) { unexpected(ip, "for"); return NULL; }
    if (!f->live) return e;
    if (has_in) {
        ip->plen = ip->argc = 0;
        const char *ws, *we;
        for (;;) {
            int tk = lex(ip, &q, e, &ws, &we);
            if (tk == K_END) break;
            if (tk != K_WORD) { unexpected(ip, tk == K_PIPE ? "|" : tk == K_AND ? "&&" : tk == K_OR ? "||" : ">"); return NULL; }
            if (!expand_word(ip, ws, we)) return NULL;
        }
        int used = 0;
        for (int i = 0; i < ip->argc; i++) {
            int len = (int)strlen(ip->argv[i]) + 1;
            if (used + len > FOR_BUF) { sh_error(ip, "for: word list too long"); return NULL; }
            memcpy(f->items + used, ip->argv[i], (size_t)len);
            used += len;
        }
        f->nitems = (uint8_t)ip->argc;
    } else {
        int used = 0;
        for (int i = 0; i < ip->npp; i++) {
            int len = (int)strlen(ip->pp[i]) + 1;
            if (used + len > FOR_BUF) { sh_error(ip, "for: word list too long"); return NULL; }
            memcpy(f->items + used, ip->pp[i], (size_t)len);
            used += len;
        }
        f->nitems = (uint8_t)ip->npp;
    }
    return e;
}

/* "fi" and "done" end a block: redirecting or piping a whole block is not supported */
static const char *after_block(struct interp *ip, const char *p)
{
    const char *q = skip_blank(p);
    if (*q == '>' || *q == '<' || *q == '|' || (*q == '&' && q[1] == '&' && 0)) {
        syntax_near(ip, *q == '|' ? "|" : *q == '>' ? ">" : "<");
        return NULL;
    }
    return p;
}

/* Handle a keyword; p is just after it. Returns where to go on, or NULL after a syntax error. */
static const char *keyword(struct interp *ip, int kw, const char *p)
{
    struct session *ss = ip->ss;
    struct frame *f = ip->nfr ? &ip->fr[ip->nfr - 1] : NULL;
    switch (kw) {
    case KW_IF: case KW_WHILE: case KW_UNTIL:
        f = push_frame(ip, kw == KW_IF ? F_IF : F_WHILE);
        if (!f) return NULL;
        f->st = S_COND;
        f->on = f->live;                    /* the condition runs */
        f->start = p;
        f->invert = kw == KW_UNTIL;
        return p;
    case KW_FOR:
        return kw_for(ip, p);
    case KW_THEN:
        if (!f || f->kind != F_IF || f->st != S_COND) return unexpected(ip, "then");
        if (f->on) f->on = ss->status == 0;
        f->taken |= f->on;                  /* |=: a skipped "elif" must not forget the branch that ran */
        f->st = S_THEN;
        return p;
    case KW_ELIF:
        if (!f || f->kind != F_IF || f->st != S_THEN) return unexpected(ip, "elif");
        f->on = f->live && !f->taken;
        f->st = S_COND;
        return p;
    case KW_ELSE:
        if (!f || f->kind != F_IF || f->st != S_THEN) return unexpected(ip, "else");
        f->on = f->live && !f->taken;
        f->taken |= f->on;
        f->st = S_ELSE;
        return p;
    case KW_FI:
        if (!f || f->kind != F_IF || f->st == S_COND) return unexpected(ip, "fi");
        if (f->live && !f->taken) ss->status = 0;       /* no branch ran: the false condition is not a failure */
        ip->nfr--;
        return after_block(ip, p);
    case KW_DO:
        if (f && f->kind == F_WHILE && f->st == S_COND) {
            if (f->on) f->on = (ss->status == 0) != f->invert;
            f->st = S_BODY;
            return p;
        }
        if (f && f->kind == F_FOR && f->st == S_HEAD) {
            f->st = S_BODY;
            f->on = f->live && f->nitems > 0;
            f->start = p;
            if (f->on && !for_set(ip, f)) { ip->nfr--; ip->bad = true; return NULL; }
            return p;
        }
        return unexpected(ip, "do");
    case KW_DONE:
        if (!f || (f->kind != F_WHILE && f->kind != F_FOR) || f->st != S_BODY) return unexpected(ip, "done");
        if (f->live && f->on) f->status = (uint8_t)ss->status;  /* the body ran */
        if (f->live && f->on && !f->brk && !ss->intr && !ss->exiting) {
            check_intr(ip);
            if (ss->intr) { ip->nfr--; return p; }
            if (f->kind == F_WHILE) {
                f->halt = false;
                f->st = S_COND;
                return f->start;
            }
            if (f->idx < f->nitems) {
                f->halt = false;
                if (!for_set(ip, f)) { ip->nfr--; return NULL; }
                return f->start;
            }
        }
        ip->nfr--;
        /* The status of a loop is that of its body, not of the condition that ended it; 0 if the body never ran */
        if (f->live && !ss->intr && !ss->exiting) ss->status = f->status;
        return after_block(ip, p);
    }
    return p;
}

/* Run (or, in a dry run, only check) the text */
static void run_text(struct interp *ip, const char *text)
{
    struct session *ss = ip->ss;
    const char *p = text;
    while (!ip->bad && !ss->intr && !ss->exiting) {
        p = skip_sep(p);
        if (!*p) break;
        const char *after;
        int kw = peek_keyword(ip, p, &after);
        if (ip->open) break;
        if (kw) {
            p = keyword(ip, kw, after);
            if (!p) { ip->bad = true; return; }
            continue;
        }
        const char *e = find_list_end(ip, p);
        if (ip->open) break;
        bool bg = *e == '&';
        if (ip->dry || exec_now(ip)) run_list(ip, p, e, bg);
        p = bg ? e + 1 : e;
    }
    if (ip->bad || ss->intr || ss->exiting) return;
    if (ip->open || ip->nfr) {
        if (ip->dry) ip->more = true;
        else sh_error(ip, "syntax error: unexpected end of file");
    }
}

static struct interp *interp_new(struct session *ss, bool dry)
{
    struct interp *ip = kcalloc(1, sizeof(*ip));
    if (!ip) { sh_message(ss->t, "-sh: out of memory"); return NULL; }
    ip->ss = ss;
    ip->dry = dry;
    return ip;
}

int sh_syntax_check(struct session *ss, const char *text)
{
    struct interp *ip = interp_new(ss, true);
    if (!ip) return 2;
    run_text(ip, text);
    int r = ip->bad ? 2 : ip->more ? 1 : 0;
    kfree(ip);
    return r;
}

/* Run script text in session ss with $0 = name0 and $1.. = params. Returns the exit status. */
int sh_exec_text(struct session *ss, const char *text, const char *name0, int argc, char **params)
{
    if (ss->depth >= MAX_SRC_DEPTH) { sh_message(ss->t, "-sh: scripts nested too deeply (max %d)", MAX_SRC_DEPTH); return 1; }
    struct interp *ip = interp_new(ss, true);
    if (!ip) return 1;
    ip->name0 = name0;
    if (!set_params(ip, argc, params)) { kfree(ip); return 1; }
    ss->depth++;
    run_text(ip, text);                     /* dry run: nothing has happened yet if the text is bad */
    int status;
    if (ip->bad) {
        status = 2;
    } else if (ip->more) {
        sh_message(ss->t, "-sh: syntax error: unexpected end of file");
        status = 2;
    } else {
        ip->dry = false;
        ip->nfr = 0;
        ip->open = false;
        run_text(ip, text);
        status = ip->bad ? 2 : ss->status;
    }
    ss->status = status;
    last_status[current_task - tasks] = (uint8_t)status;
    ss->depth--;
    kfree(ip);
    return status;
}

int sh_source_file(struct session *ss, const char *path)
{
    char *text = read_script(ss->t, path);
    if (!text) return 1;
    int st = sh_exec_text(ss, text, path, 0, NULL);
    kfree(text);
    return st;
}

static bool peek_plain_keyword(const char *w)
{
    static const char *const kw[] = { "if", "then", "elif", "else", "fi", "for", "while", "until", "do", "done", "in", NULL };
    for (int i = 0; kw[i]; i++) if (!strcmp(kw[i], w)) return true;
    return false;
}

bool shell_word_reserved(const char *word) { return is_builtin(word) || peek_plain_keyword(word); }

const char *sh_word_at(int n)
{
    static const char *const kw[] = { "if", "then", "elif", "else", "fi", "for", "while", "until", "do", "done" };
    for (const struct builtin *b = builtins; b->name; b++)
        if (n-- == 0) return b->name;
    return n < (int)(sizeof(kw) / sizeof(kw[0])) ? kw[n] : NULL;
}

/* ---- "cmd &" ---- */
struct bg_job {
    struct tty *t;
    bool vars_valid;
    char line[LINE_MAX];
    struct var vars[MAX_VARS];
};

/* A background job that is one plain command (every service that init starts is) does not need an
 * interpreter: running it directly saves the several KB of shell state that would otherwise stay
 * allocated for as long as the service lives. Returns false if the line needs the real shell. */
static bool run_plain(struct bg_job *job)
{
    /* the words are cut in a copy of their own: job is freed before the command runs */
    char *line __attribute__((cleanup(free_text))) = NULL, *argv[12];
    int argc = 0;
    if (job->vars_valid) return false;
    for (const char *p = job->line; *p; p++)
        if (strchr(";|&<>$\"'\\#(){}=`!*?[]~", *p)) return false;
    size_t size = strlen(job->line) + 1;
    if (!(line = kmalloc(size))) return false;
    strlcpy(line, job->line, size);
    for (char *p = line; *p; ) {
        while (*p == ' ' || *p == '\t') *p++ = 0;
        if (!*p) break;
        if (argc == 12) return false;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    if (!argc || is_builtin(argv[0]) || peek_plain_keyword(argv[0])) return false;
    const struct cmd *c = shell_find_cmd(argv[0]);
    struct pkg_cmd prog;
    if (!c && proc_cmd_lookup(argv[0], &prog)) c = &prog.cmd;    /* a program: system app, installed app or ELF file */
    if (!c) return false;                           /* let the shell print its usual message */
    if ((c->flags & CMD_ROOT) && current_task->uid) return false;
    struct tty *t = job->t;
    kfree(job);                                     /* line and argv are not part of it */
    int r = c->fn ? c->fn(t, argc, argv) : app_call(c, t, argc, argv);
    if (r == -2) tprintf(t, "usage: %s %s\n", c->name, c->usage);
    last_status[current_task - tasks] = (uint8_t)(r == 0 ? 0 : (r > 0 && r < 256) ? r : 1);
    return true;
}

static void bg_task(void *arg)
{
    struct bg_job *job = arg;
    irq_state_t bgf = arch_irq_save();      /* flags is also written by task_kill() on another core (TF_KILLED) */
    current_task->flags |= TF_BG;
    arch_irq_restore(bgf);
    if (run_plain(job)) return;
    struct session *ss = kmalloc(sizeof(*ss));
    if (ss) {
        sh_session_init(ss, job->t, false);
        if (job->vars_valid) memcpy(ss->vars, job->vars, sizeof(ss->vars));
        sh_exec_text(ss, job->line, "sh", 0, NULL);
        kfree(ss);
    }
    kfree(job);
}

/* The first word of a command line, for the name of a task */
static void first_word(const char *s, char *out, int max)
{
    s = skip_blank(s);
    int n = 0;
    while (s[n] && !is_blank(s[n]) && s[n] != ';' && s[n] != '&' && s[n] != '|' && s[n] != '>' && n < max - 1) { out[n] = s[n]; n++; }
    out[n] = 0;
}

/* The kernel stack of the task of a command line ("cmd &", a cron line, a service). The task keeps a small one only
 * when the line is one built-in command with nothing that could chain or substitute another. Every other line may
 * run a program in this very task (by name or by path, from a script, after ";"), so it gets what a process needs.
 * The rule does not look the program up: a path can be longer than the first word kept here. */
static uint32_t job_stack(const char *line, const struct cmd *builtin)
{
    bool single = true;
    for (const char *c = line; *c; c++)
        if (*c == ';' || *c == '&' || *c == '|' || *c == '`' || *c == '$' || *c == '(' || *c == '\n') single = false;
    if (!builtin || (builtin->flags & CMD_PROCESS) || !single) return PROC_KSTACK;
    return builtin->stack > 8192 ? builtin->stack : 8192;
}

static int spawn(struct session *ss, const char *line, int len, struct tty *t, const char *name, uint32_t *serial)
{
    if (len >= LINE_MAX) { sh_message(t, "-sh: command too long"); return -1; }
    struct bg_job *job = kmalloc_owner(sizeof(*job), OWNER_KERNEL);
    if (!job) return -1;
    job->t = t;
    memcpy(job->line, line, (size_t)len);
    job->line[len] = 0;
    job->vars_valid = ss != NULL;
    if (ss) memcpy(job->vars, ss->vars, sizeof(job->vars));
    char word[32];
    first_word(line, word, sizeof(word));
    uint32_t stack = job_stack(job->line, shell_find_cmd(word));
    /* The job belongs to the new task from the start: if the task is killed or faults before bg_task frees it,
     * the block is reclaimed with the rest of the task's memory. (It used to stay kernel-owned, and every
     * killed "app &" leaked sizeof(struct bg_job), about 3 KB.) Interrupts are off so that the task cannot
     * run, end and be collected between its creation and the change of owner. */
    task_make_room();                   /* now: task_create() does not collect with interrupts masked */
    irq_state_t f = arch_irq_save();
    int pid = task_create(name, bg_task, job, stack, 2, t);
    if (pid >= 0) heap_set_owner(job, pid);
    if (pid >= 0) tasks[pid].pgrp = 0;  /* a process group of its own, not that of the app that launches it */
    if (pid >= 0 && ss) tasks[pid].dev_uid = current_task->dev_uid;   /* "&" of a shell: not a service or cron job */
    if (pid >= 0 && serial) *serial = tasks[pid].serial;    /* here: later the slot may hold another task */
    arch_irq_restore(f);
    if (pid < 0) kfree(job);
    return pid;
}

int shell_spawn(const char *line, struct tty *t, const char *name)
{
    return spawn(NULL, line, (int)strlen(line), t, name, NULL);
}

/* The same, and the serial of the new task with it: pid and serial together name exactly this task
 * (task_alive), also after it has ended and its slot was given to another one. */
int shell_spawn_serial(const char *line, struct tty *t, const char *name, uint32_t *serial)
{
    return spawn(NULL, line, (int)strlen(line), t, name, serial);
}

/* "list &" from a script or a typed line: returns the status of starting the job */
int sh_spawn_job(struct session *ss, const char *line, int len, struct tty *t)
{
    char word[32];
    first_word(line, word, sizeof(word));
    bool plain = word[0] != 0;
    for (const char *c = word; *c; c++)
        if (!is_alpha(*c) && !is_digit(*c) && *c != '-' && *c != '.') plain = false;
    struct pkg_cmd prog;
    if (plain && !shell_is_builtin(word) && !shell_find_cmd(word) && !proc_cmd_lookup(word, &prog) && !strchr(word, '=') &&
        strcmp(word, "if") && strcmp(word, "for") && strcmp(word, "while")) {
        sh_message(t, "-sh: %s: command not found", word);
        return 127;
    }
    int pid = spawn(ss, line, len, t, word[0] ? word : "sh", NULL);
    if (pid < 0) { sh_message(t, "-sh: cannot create task"); return 1; }
    if (!(current_task->flags & TF_BG) || ss->interactive) tprintf(t, "[%d]\n", pid);
    return 0;
}
