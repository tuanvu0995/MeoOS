/* What each part of a typed line is, for the colours of the prompt and for completion. A scanner of its own:
 * it follows the rules of sh_interp.c closely enough to colour a line, but it must cope with a line that is not
 * finished, and it never expands or runs anything. */
#include "edit.h"

struct scan {
    struct assist *a;
    const char *s;
    int  len, i;
    const char *home;
    uint8_t *cls;
    struct word *w;
    int  n;                 /* bytes in w->value */
    int  subst;             /* open "$(" */
    bool backquote;
};

static void mark(struct scan *c, int from, int to, uint8_t kind)
{
    for (int i = from; c->cls && i < to && i < c->len; i++) c->cls[i] = kind;
}

static void take(struct scan *c, char ch)
{
    if (c->n < (int)sizeof(c->w->value) - 1) c->w->value[c->n++] = ch;
}

static bool is_name(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
}

static bool ends_word(const struct scan *c, char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == ';' || ch == '&' || ch == '|' || ch == '<' || ch == '>' ||
           ch == '`' || (ch == ')' && c->subst);
}

/* "$name", "${name}", "$?" or "$((...))" at c->i; false for "$(", which starts a command */
static bool variable(struct scan *c)
{
    int from = c->i, i = from + 1;
    if (i < c->len && c->s[i] == '(') {
        if (i + 1 >= c->len || c->s[i + 1] != '(') return false;
        for (i += 2; i < c->len && !(c->s[i - 1] == ')' && c->s[i] == ')'); i++) { }
        if (i < c->len) i++; else c->w->dangling = true;
    } else if (i < c->len && c->s[i] == '{') {
        while (i < c->len && c->s[i] != '}') i++;
        if (i < c->len) i++; else c->w->dangling = true;
    } else if (i < c->len && strchr("?#@*", c->s[i])) {
        i++;
    } else {
        while (i < c->len && is_name(c->s[i])) i++;
        if (i == from + 1) { take(c, '$'); c->i = i; return true; }        /* a lone '$' is text */
    }
    mark(c, from, i, HL_VARIABLE);
    c->w->literal = false;
    c->i = i;
    return true;
}

static void word(struct scan *c)
{
    struct word *w = c->w;
    c->n = 0;
    w->literal = true;
    w->dangling = false;
    w->quote = 0;
    while (c->i < c->len) {
        char ch = c->s[c->i];
        if (!w->quote && ends_word(c, ch)) break;
        if (ch == '$' && w->quote != '\'') {
            if (variable(c)) continue;
            if (!w->quote) break;                   /* "$(": a command starts */
            w->literal = false;                     /* in quotes it stays part of the string */
        }
        if (ch == w->quote) {
            mark(c, c->i, c->i + 1, HL_STRING);
            w->quote = 0;
            c->i++;
            continue;
        }
        if (!w->quote && (ch == '\'' || ch == '"')) {
            mark(c, c->i, c->i + 1, HL_STRING);
            w->quote = ch;
            c->i++;
            continue;
        }
        if (ch == '\\' && w->quote != '\'') {
            char next = c->i + 1 < c->len ? c->s[c->i + 1] : 0;
            if (!next) { w->dangling = true; c->i++; break; }
            if (!w->quote || next == '"' || next == '\\' || next == '$') {
                if (w->quote) mark(c, c->i, c->i + 2, HL_STRING);
                take(c, next);
                c->i += 2;
                continue;
            }
        }
        if (w->quote) mark(c, c->i, c->i + 1, HL_STRING);
        else if (ch == '*' || ch == '?' || ch == '[') w->literal = false;
        take(c, ch);
        c->i++;
    }
    w->value[c->n] = 0;
}

static bool in_list(const char *s, const char *list)
{
    size_t n = strlen(s);
    for (const char *p = list; n && (p = strstr(p, s)); p++)
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || !p[n])) return true;
    return false;
}

/* NAME=value in front of a command: the length of "NAME=", or 0 */
static int assignment(const char *s, int n)
{
    int i = 0;
    while (i < n && is_name(s[i])) i++;
    return i && i < n && s[i] == '=' && !(s[0] >= '0' && s[0] <= '9') ? i + 1 : 0;
}

void hl_scan(struct assist *a, const char *line, int len, const char *home, bool typing, uint8_t *cls,
             struct word *w)
{
    struct scan c = { a, line, len, 0, home, cls, w, 0, 0, false };
    bool command = true, redirect = false, open = false;    /* open: the line ends inside the last word */
    memset(w, 0, sizeof(*w));
    if (cls) memset(cls, HL_PLAIN, (size_t)len);
    while (c.i < len) {
        char ch = line[c.i];
        int from = c.i;
        open = false;
        if (ch == ' ' || ch == '\t' || ch == '\n') { c.i++; continue; }
        if (ch == '#') { mark(&c, from, len, HL_COMMENT); c.i = len; command = false; break; }
        bool fd = (ch == '2' || ch == '1') && c.i + 1 < len && line[c.i + 1] == '>';
        bool subst = ch == '$' && c.i + 1 < len && line[c.i + 1] == '(' && !(c.i + 2 < len && line[c.i + 2] == '(');
        if (fd || ch == '>' || ch == '<') {
            c.i += fd ? 2 : 1;
            if (c.i < len && line[c.i] == '>') c.i++;
            if (c.i < len && line[c.i] == '&') { c.i += c.i + 1 < len ? 2 : 1; redirect = false; }
            else redirect = true;
            mark(&c, from, c.i, HL_OPERATOR);
            continue;
        }
        if (ch == '|' || ch == '&' || ch == ';' || ch == '`' || (ch == ')' && c.subst) || subst) {
            c.i += subst || ((ch == '|' || ch == '&') && c.i + 1 < len && line[c.i + 1] == ch) ? 2 : 1;
            mark(&c, from, c.i, HL_OPERATOR);
            bool closes = ch == ')' || (ch == '`' && c.backquote);
            if (subst) c.subst++;
            else if (ch == ')') c.subst--;
            else if (ch == '`') c.backquote = !c.backquote;
            command = !closes;
            redirect = false;
            w->cmd[0] = 0;
            continue;
        }
        word(&c);
        open = c.i >= len;
        w->command = command && !redirect;
        w->redirect = redirect;
        int end = c.i, eq = w->command ? assignment(line + from, end - from) : 0;
        bool typed_now = open && typing;
        if (eq) {
            mark(&c, from, from + eq, HL_VARIABLE);
        } else if (w->command) {
            if (in_list(w->value, "if then else elif while until do time")) {
                mark(&c, from, end, HL_CMD);
            } else {
                if (w->literal && c.n) {
                    int known = strchr(w->value, '/') ? assist_exists(a, w->value, home) * 2
                                                      : assist_command(a, w->value);
                    if (known == 2) mark(&c, from, end, HL_CMD);
                    else if (!typed_now || !known) mark(&c, from, end, HL_UNKNOWN);
                }
                strlcpy(w->cmd, w->value, sizeof(w->cmd));
                command = false;
            }
        } else if (cls && w->literal && c.n && w->value[0] != '-' && assist_exists(a, w->value, home)) {
            for (int i = from; i < end; i++) if (cls[i] == HL_PLAIN) cls[i] = HL_PATH;
        }
        if (!open) redirect = false;
    }
    if (!open) {                                /* the line ends between words: an empty one follows */
        w->command = command && !redirect;
        w->redirect = redirect;
        w->literal = true;
        w->dangling = false;
        w->quote = 0;
        w->value[0] = 0;
    }
}
