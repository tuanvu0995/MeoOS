/* Command-line shell. It only talks through struct tty, so it can be reused for SSH sessions. */
#include "kernel.h"
#include "shell.h"
#include "sh.h"
#include "edit.h"
#include "history.h"
#include "vfs.h"
#include "pathbuf.h"
#include "users.h"
#include "utf8.h"
#include "pty.h"            /* tty_winsize() */
#include "monocypher.h"         /* crypto_wipe(): a clear that the compiler does not remove */

/* An interactive session: line editor, history and the language state (variables, status) */
struct shell {
    struct tty *t;
    struct session ss;
    char line[LINE_MAX];
    char acc[ACC_MAX];              /* the command being typed, which may span several lines */
    char prompt[VPATH_MAX + USER_NAME_MAX + 16];
    const char *cur_prompt;
    struct history history;
    struct assist assist;           /* colours, suggestions and completion at the prompt */
};

static const struct cmd *const tables[] = { fs_cmds, text_cmds, sys_cmds, user_cmds, net_cmds,
#ifndef CONFIG_NO_SSHD              /* make SSHD=0: an image without the SSH server */
                                            net_service_cmds,
#endif
                                            httpd_cmds, platform_cmds, init_cmds, script_cmds, time_cmds, firewall_cmds, NULL };
const struct cmd *const *shell_cmd_tables(void) { return tables; }

/* Written once each while the modules start, one after the other; read without a lock */
static struct { const struct cmd *from; int n; } more[4];

bool commands_register(const struct cmd *from, const struct cmd *end)
{
    for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++) {
        if (more[i].from) continue;
        more[i].from = from;
        __atomic_store_n(&more[i].n, (int)(end - from), __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

void commands_module_lost(const void *start, size_t size)
{
    for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++)
        if ((uintptr_t)more[i].from - (uintptr_t)start < size) __atomic_store_n(&more[i].n, 0, __ATOMIC_RELEASE);
}

const struct cmd *shell_app_at(int n)
{
    if (n < app_count()) return &__apps_start[n];
    n -= app_count();
    for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++) {
        int have = __atomic_load_n(&more[i].n, __ATOMIC_ACQUIRE);
        if (n < have) return &more[i].from[n];
        n -= have;
    }
    return NULL;
}

const struct cmd *shell_find_cmd(const char *name)
{
    for (int i = 0; tables[i]; i++)
        for (const struct cmd *c = tables[i]; c->name; c++)
            if (!strcmp(c->name, name)) return c;
    const struct cmd *a;
    for (int i = 0; (a = shell_app_at(i)); i++)
        if (!strcmp(a->name, name)) return a;
    return NULL;
}

const struct cmd *shell_cmd_at(int n)
{
    for (int i = 0; tables[i]; i++)
        for (const struct cmd *c = tables[i]; c->name; c++)
            if (n-- == 0) return c;
    return shell_app_at(n);
}

/* ---- typed text ----
 * A line is UTF-8. Keys below 0x80 are handled one by one (controls, ASCII); the bytes of any other
 * character are collected until it is whole (struct utf8_in), so a sequence may arrive in pieces, and
 * bytes that are not well-formed UTF-8 are dropped without touching the line. A character is added or
 * removed whole, never a part of it; one that does not fit in the buffer is refused whole. */

/* A byte >= 0x80 arrived. When it completes a printable character that still fits, append it to
 * line[0..len) (room for max bytes including the final NUL) and echo it. Returns the new length. */
static int line_add_byte(struct tty *t, struct utf8_in *in, char *line, int len, int max, int byte, bool echo)
{
    char ch[4];
    uint32_t cp;
    int n = utf8_feed(in, byte, ch, &cp);
    if (n <= 0 || cp < 0xA0 || len + n > max - 1) return len;      /* not whole yet, a C1 control, or no room */
    memcpy(line + len, ch, (size_t)n);
    if (echo) t->write(t, ch, n);
    return len + n;
}

/* Backspace: remove the last letter (a character with the combining marks that follow it) and rub out
 * the columns it took on the screen. Returns the new length. */
static int line_del_last(struct tty *t, char *line, int len, bool echo)
{
    int cols;
    if (!len) return 0;
    len = utf8_last_unit(line, len, &cols);
    while (echo && cols-- > 0) tputs(t, "\b \b");
    return len;
}

/* Plain line input for prompts such as login and passwords. Returns the length, -1 on Ctrl-C/Ctrl-D.
 * Without echo (a password) nothing typed is shown. The bytes of an unfinished character are wiped
 * before returning: they may be part of a password. */
int shell_read_line(struct tty *t, char *buf, int max, bool echo)
{
    struct utf8_in in = { 0 };
    int len = 0, last = 0, ret;
    for (;;) {
        int c = tty_getc(t);
        if (c < 0) { ret = -1; break; }
        if (c >= 0x80) { len = line_add_byte(t, &in, buf, len, max, c, echo); continue; }
        utf8_reset(&in);
        if (c == '\n' && last == '\r') { last = c; continue; }
        last = c;
        if (c == '\r' || c == '\n') { tputs(t, "\n"); ret = len; break; }
        if (c == 0x03 || c == 0x04) { tputs(t, "\n"); ret = -1; break; }
        if (c == 0x7F || c == 0x08) {
            len = line_del_last(t, buf, len, echo);
        } else if (c >= 0x20 && len < max - 1) {
            buf[len++] = (char)c;
            if (echo) { char ch = (char)c; t->write(t, &ch, 1); }
        }
    }
    buf[ret < 0 ? 0 : len] = 0;
    crypto_wipe(&in, sizeof(in));
    return ret;
}

static void make_prompt(struct shell *sh)
{
    const char *cwd = current_task->cwd, *home = sh->ss.user.home;
    size_t hl = strlen(home);
    char mark = current_task->uid ? '$' : '#';
    if (hl > 1 && !strncmp(cwd, home, hl) && (cwd[hl] == 0 || cwd[hl] == '/'))
        ksnprintf(sh->prompt, sizeof(sh->prompt), "%s@meoos:~%s%c ", sh->ss.user.name, cwd + hl, mark);
    else
        ksnprintf(sh->prompt, sizeof(sh->prompt), "%s@meoos:%s%c ", sh->ss.user.name, cwd, mark);
}

#define TITLE_MAX 64            /* bytes of the directory in the title; a longer one keeps its end */

/* Tell the terminal which directory the prompt is in, as the title of its window or tab (OSC 2). A directory
 * name is any bytes: only whole printable characters go in, so it cannot end the sequence or start another. */
__attribute__((noinline)) static void set_title(struct shell *sh)
{
    const char *cwd = current_task->cwd, *home = sh->ss.user.home;
    size_t hl = strlen(home);
    PATH_BUF(path);
    PATH_BUF(clean);
    if (!path || !clean) return;
    if (hl > 1 && !strncmp(cwd, home, hl) && (cwd[hl] == 0 || cwd[hl] == '/'))
        ksnprintf(path, VPATH_MAX, "~%s", cwd + hl);
    else
        strlcpy(path, cwd, VPATH_MAX);
    int len = 0;
    for (int i = 0, n = (int)strlen(path); i < n; ) {
        uint32_t cp;
        int k = utf8_decode(path + i, n - i, &cp);
        if (k <= 0) { i++; continue; }
        if (cp >= 0x20 && !(cp >= 0x7F && cp < 0xA0)) { memcpy(clean + len, path + i, (size_t)k); len += k; }
        i += k;
    }
    clean[len] = 0;
    int from = len > TITLE_MAX ? len - TITLE_MAX : 0;
    while (((uint8_t)clean[from] & 0xC0) == 0x80) from++;       /* not inside a character */
    tprintf(sh->t, "\x1b]2;%s%s\x07", from ? "..." : "", clean + from);
}

/* ---- the line editor of the prompt ----
 * The line is edited in sh->line with a cursor at a byte offset that is always between two letters (a
 * character with its combining marks). Typing and backspace at the end of the line, the common case,
 * write only the character or "\b \b". Everything else repaints: go back to the start of the prompt,
 * print prompt and line, clear what follows, put the cursor in place. Positions are computed in screen
 * columns (utf8_width()), and in rows when the width of the terminal is known (a pty: tty_winsize()),
 * so a line that wraps at the edge is repainted and left correctly with ordinary cursor movement; no
 * terminal mode is switched on for it. A terminal that cannot tell its width (the serial console, ssh)
 * is taken to be as wide as the variable COLUMNS says; without it the editor assumes that the line does
 * not wrap.
 *
 * On a terminal that takes colours (e->colour) the functions below only change the line; view.c draws it,
 * with colours and a grey suggestion, once no more input is waiting. */
struct edit {
    struct shell *sh;
    int len, pos;               /* bytes in sh->line, cursor */
    int width;                  /* columns of the terminal, 0 = unknown */
    int row;                    /* screen row of the cursor, counted from the row the prompt starts on */
    bool colour;
    struct view_at at;          /* with colour: where the cursor and the end of the prompt are */
};

/* Where the cursor is after s[0..n) is written from (*row, *col): a character that does not fit in the
 * rest of the row starts the next one */
void view_lay(const char *s, int n, int width, int *row, int *col)
{
    for (int i = 0; i < n; ) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp), w = 1;
        if (k > 0) w = utf8_width(cp); else k = 1;
        if (width && *col + w > width) { (*row)++; *col = 0; }
        *col += w;
        i += k;
    }
}

/* Row and column of the cursor when it stands after the first n bytes of the line */
static void cursor_at(const struct edit *e, int n, int *row, int *col)
{
    *row = *col = 0;
    view_lay(e->sh->cur_prompt, (int)strlen(e->sh->cur_prompt), e->width, row, col);
    view_lay(e->sh->line, n, e->width, row, col);
}

static void repaint(struct edit *e)
{
    struct tty *t = e->sh->t;
    int row, col, erow, ecol;
    if (e->colour) return;
    if (e->row) tprintf(t, "\x1b[%dA", e->row);
    tputs(t, "\r");
    tputs(t, e->sh->cur_prompt);
    t->write(t, e->sh->line, e->len);
    cursor_at(e, e->len, &erow, &ecol);
    /* a full row: go to the next by letting the terminal wrap, so that it knows the line goes on there and can
     * join the rows again when it is made wider or narrower */
    if (e->width && ecol == e->width) { tputs(t, WRAP); erow++; ecol = 0; }
    tputs(t, "\x1b[J");
    cursor_at(e, e->pos, &row, &col);
    if (e->width && col == e->width) { row++; col = 0; }
    if (row != erow || col != ecol) {
        if (erow > row) tprintf(t, "\x1b[%dA", erow - row);
        tputs(t, "\r");
        if (col) tprintf(t, "\x1b[%dC", col);
    }
    e->row = row;
}

/* End of the letter that starts at byte i: the character and the combining marks after it */
static int next_unit(const char *s, int len, int i)
{
    bool first = true;
    while (i < len) {
        uint32_t cp;
        int k = utf8_decode(s + i, len - i, &cp);
        if (!first && !(k > 0 && utf8_width(cp) == 0)) break;
        i += k > 0 ? k : 1;
        first = false;
    }
    return i;
}

/* Remove bytes [from, to) of the line and repaint */
static void cut(struct edit *e, int from, int to)
{
    if (from >= to) return;
    memmove(e->sh->line + from, e->sh->line + to, (size_t)(e->len - to));
    e->len -= to - from;
    e->pos = from;
    repaint(e);
}

/* Insert one whole character at the cursor; refused when the line is full */
static void insert(struct edit *e, const char *ch, int n)
{
    struct tty *t = e->sh->t;
    char *line = e->sh->line;
    int row0, col0, row1, col1;
    if (e->len + n > LINE_MAX - 1) return;
    bool at_end = e->pos == e->len;
    cursor_at(e, e->len, &row0, &col0);
    memmove(line + e->pos + n, line + e->pos, (size_t)(e->len - e->pos));
    memcpy(line + e->pos, ch, (size_t)n);
    e->pos += n;
    e->len += n;
    if (e->colour) return;
    cursor_at(e, e->len, &row1, &col1);
    if (at_end && row1 == row0 && !(e->width && col1 == e->width)) t->write(t, ch, n);
    else repaint(e);
}

static void backspace(struct edit *e)
{
    int cols, row0, col0, row1, col1;
    if (!e->pos) return;
    int start = utf8_last_unit(e->sh->line, e->pos, &cols);
    if (e->pos != e->len || e->colour) { cut(e, start, e->pos); return; }
    cursor_at(e, e->len, &row0, &col0);
    cursor_at(e, start, &row1, &col1);
    if (e->width && col0 == e->width) row0++;               /* a full row: the cursor stands on the next one */
    if (row1 != row0) { cut(e, start, e->pos); return; }    /* back across the edge of the screen */
    e->len = e->pos = start;
    while (cols-- > 0) tputs(e->sh->t, "\b \b");
}

/* The key after ESC: 'A' 'B' up and down, 'C' 'D' right and left, 'H' home, 'F' end, '3' delete; 0 for
 * anything else, 'w' for Right with a modifier (Ctrl or Alt: one word). Accepted: ESC [ x and ESC O x (application cursor keys) with x one of A B C D H F,
 * ESC [ 1 ~ and 7 ~ (home), 4 ~ and 8 ~ (end), 3 ~ (delete); parameters such as "1;5" are read over. */
static int escape_key(struct tty *t)
{
    int c = tty_getc(t), num = 0;
    if (c != '[' && c != 'O') return 0;
    for (int i = 0; i < 8; i++) {
        c = tty_getc(t);
        if (c >= '0' && c <= '9') { if (i == 0 || num) num = num * 10 + (c - '0'); continue; }
        if (c == ';') { num = -1000; continue; }            /* a modifier follows: only the final letter counts */
        break;
    }
    if (c == 'C' && num < 0) return 'w';
    if (c == '~') return num == 1 || num == 7 ? 'H' : num == 4 || num == 8 ? 'F' : num == 3 ? '3' : 0;
    return c >= 'A' && c <= 'H' && c != 'E' && c != 'G' ? c : 0;
}

/* A variable as a number, or `unset` */
static int number_var(const struct session *ss, const char *name, int unset)
{
    for (int i = 0; i < MAX_VARS; i++)
        if (!strcmp(ss->vars[i].name, name)) return atoi(ss->vars[i].val);
    return unset;
}

static bool input_waiting(struct tty *t) { return t->avail && t->avail(t) > 0; }

static void draw(struct edit *e, bool hint)
{
    struct shell *sh = e->sh;
    if (hint && e->pos == e->len) assist_hint(&sh->assist, sh->line, e->len, &sh->history, sh->ss.user.home);
    view_draw(&sh->assist, sh->t, &e->at, sh->line, e->len, e->pos, sh->ss.user.home, hint);
}

/* The prompt on a fresh line, with nothing behind it on the screen yet */
static void show_prompt(struct edit *e)
{
    struct tty *t = e->sh->t;
    int col = 0;
    tputs(t, e->sh->cur_prompt);
    cursor_at(e, 0, &e->row, &col);                         /* a long prompt may itself wrap */
    if (e->width && col == e->width) { tputs(t, WRAP); e->row++; col = 0; }
    e->at = (struct view_at){ e->row, col, e->row, col, e->width };
    e->sh->assist.shown = 0;
    e->sh->assist.hint_shown = false;
}

/* A pty may be resized while a line is typed. The terminal then wraps its lines anew and the cursor stays with
 * its text, so the row it is on now follows from the new width; the line is repainted for it. */
static void fit(struct edit *e)
{
    int cols, rows, row, col;
    if (!tty_winsize(e->sh->t, &cols, &rows)) return;
    if (cols < 20) cols = 0;
    if (cols == e->width) return;
    e->width = cols;
    cursor_at(e, e->pos, &row, &col);
    if (e->width && col == e->width) row++;
    if (!e->colour) {
        e->row = row;
        repaint(e);
        return;
    }
    /* with colour, what is remembered of the screen is stale: back to the start of the prompt and draw again */
    if (row) tprintf(e->sh->t, "\x1b[%dA", row);
    tputs(e->sh->t, "\r\x1b[J");
    show_prompt(e);
    draw(e, true);
}

/* Leave the line: the grey text goes, the cursor ends up behind the whole line */
static void leave(struct edit *e)
{
    bool moved = e->pos != e->len;
    e->pos = e->len;
    if (e->colour) draw(e, false);
    else if (moved) repaint(e);
}

/* Take the suggestion that is on the screen: all of it, or its next word. False if there is none. */
static bool accept(struct edit *e, bool one_word)
{
    struct assist *a = &e->sh->assist;
    if (!e->colour || !a->hint_shown || e->pos != e->len) return false;
    int n = 0, h = (int)strlen(a->hint);
    if (one_word) {
        while (n < h && (a->hint[n] == ' ' || a->hint[n] == '/')) n++;
        while (n < h && a->hint[n] != ' ' && a->hint[n] != '/') n++;
        if (n < h && a->hint[n] == '/') n++;
    } else n = h;
    if (e->len + n > LINE_MAX - 1) return false;
    memcpy(e->sh->line + e->len, a->hint, (size_t)n);
    e->len += n;
    e->pos = e->len;
    return true;
}

/* Tab: complete the word before the cursor; the second one lists the choices */
__attribute__((noinline)) static void complete(struct edit *e, bool again)
{
    struct shell *sh = e->sh;
    char *add = sh->assist.add;
    if (input_waiting(sh->t)) return;                       /* a tab in pasted text is not a request */
    sh->line[e->len] = 0;
    if (again) {
        /* the list goes below the line: only then is the line left */
        assist_complete(&sh->assist, sh->t, sh->line, e->pos, sh->ss.user.home, e->width, false, add, LINE_MAX);
        if (!add[0]) {
            int pos = e->pos;
            leave(e);
            if (assist_complete(&sh->assist, sh->t, sh->line, pos, sh->ss.user.home, e->width, true, add, LINE_MAX)) {
                show_prompt(e);
                e->pos = pos;
                repaint(e);                                 /* without colour; else the next round draws */
                return;
            }
            e->pos = pos;
            repaint(e);
            return;
        }
    }
    assist_complete(&sh->assist, sh->t, sh->line, e->pos, sh->ss.user.home, e->width, false, add, LINE_MAX);
    for (int i = 0; add[i]; ) {
        uint32_t cp;
        int k = utf8_decode(add + i, (int)strlen(add + i), &cp);
        if (k <= 0) break;
        insert(e, add + i, k);
        i += k;
    }
}

/* Line editor with history. Returns the line length, -1 on Ctrl-D on an empty line or when the terminal
 * is gone, -2 on Ctrl-C.
 * Keys: Left, Right, Home / Ctrl-A, End / Ctrl-E, Backspace, Delete / Ctrl-D, Ctrl-W (word before the
 * cursor), Ctrl-K (to the end), Ctrl-U (whole line), Ctrl-L (clear the screen), Up, Down (history), Tab
 * (completion). At the end of the line Right, End, Ctrl-E and Ctrl-F take the grey suggestion, and Ctrl-Right or
 * Alt-Right one word of it. Enter runs what was typed, never the grey text. */
/* Not inlined into shell_run(): a command runs below the frame of shell_run(), once per nested shell ("su"),
 * and what only the prompt needs must be gone from the stack by then */
__attribute__((noinline)) static int readline(struct shell *sh, const char *prompt)
{
    struct tty *t = sh->t;
    struct edit e = { .sh = sh };
    struct utf8_in in = { 0 };
    char *line = sh->line, ch[4];
    int hist_pos = sh->history.count, last = 0, cols = 0, rows = 0;
    if (!tty_winsize(t, &cols, &rows)) cols = number_var(&sh->ss, "COLUMNS", t->cols);
    if (cols >= 20) e.width = cols;
    /* colours and grey suggestions: where the terminal is known to take them (a pty, ssh with a terminal),
     * or where HIGHLIGHT=1 says so; HIGHLIGHT=0 turns them off */
    e.colour = number_var(&sh->ss, "HIGHLIGHT", t->ansi) != 0;
    sh->cur_prompt = prompt;
    assist_reset(&sh->assist);
    show_prompt(&e);
    bool tabbed = false;
    for (;;) {
        if (e.colour && !input_waiting(t)) draw(&e, true);
        int c = tty_getc(t);
        if (c < 0) return -1;
        fit(&e);                                            /* costs a look at the size, nothing more */
        if (c >= 0x80) {
            uint32_t cp;
            int n = utf8_feed(&in, c, ch, &cp);
            if (n > 0 && cp >= 0xA0) {                      /* whole, and not a C1 control */
                insert(&e, ch, n);
                sh->assist.hint_shown = tabbed = false;
            }
            continue;
        }
        utf8_reset(&in);
        if (c == '\n' && last == '\r') { last = c; continue; }
        last = c;
        if (c == 0x1B) c = 0x100 + escape_key(t);
        /* the grey text can be taken only while it is what the screen shows */
        bool shown = sh->assist.hint_shown;
        sh->assist.hint_shown = false;
        bool again = tabbed;
        tabbed = c == '\t';
        if (c == '\t') {
            complete(&e, again);
            continue;
        }
        if (c == 0x06 || c == 0x05 || c == 0x100 + 'C' || c == 0x100 + 'F' || c == 0x100 + 'w') {
            sh->assist.hint_shown = shown;
            bool took = accept(&e, c == 0x100 + 'w');
            sh->assist.hint_shown = false;
            if (took) continue;
            if (c == 0x06 || c == 0x100 + 'w') c = 0x100 + 'C';
        }
        if (c == '\r' || c == '\n') {
            leave(&e);                                  /* the cursor below the whole line */
            tputs(t, "\n");
            line[e.len] = 0;
            return e.len;
        } else if (c == 0x7F || c == 0x08) {
            backspace(&e);
        } else if (c == 0x03) {             /* Ctrl-C */
            leave(&e);
            tputs(t, "^C\n");
            line[0] = 0;
            return -2;
        } else if (c == 0x04 && !e.len) {   /* Ctrl-D on an empty line: log out */
            tputs(t, "\n");
            return -1;
        } else if (c == 0x04 || c == 0x100 + '3') {     /* Delete */
            cut(&e, e.pos, next_unit(line, e.len, e.pos));
        } else if (c == 0x100 + 'D') {      /* Left */
            if (e.pos) { e.pos = utf8_last_unit(line, e.pos, NULL); repaint(&e); }
        } else if (c == 0x100 + 'C') {      /* Right */
            if (e.pos < e.len) { e.pos = next_unit(line, e.len, e.pos); repaint(&e); }
        } else if (c == 0x01 || c == 0x100 + 'H') {     /* Ctrl-A, Home */
            if (e.pos) { e.pos = 0; repaint(&e); }
        } else if (c == 0x05 || c == 0x100 + 'F') {     /* Ctrl-E, End */
            if (e.pos != e.len) { e.pos = e.len; repaint(&e); }
        } else if (c == 0x0B) {             /* Ctrl-K */
            cut(&e, e.pos, e.len);
        } else if (c == 0x17) {             /* Ctrl-W: the blanks before the cursor, then the word before them */
            int from = e.pos;
            while (from > 0 && line[from - 1] == ' ') from--;
            while (from > 0 && line[from - 1] != ' ') from--;
            cut(&e, from, e.pos);
        } else if (c == 0x15) {             /* Ctrl-U */
            e.len = e.pos = 0;
            repaint(&e);
        } else if (c == 0x0C) {             /* Ctrl-L */
            tputs(t, "\x1b[2J\x1b[H");
            e.row = 0;
            if (e.colour) show_prompt(&e);
            else repaint(&e);
        } else if (c == 0x100 + 'A' || c == 0x100 + 'B') {  /* Up, Down: history */
            if (c == 0x100 + 'A' && hist_pos > 0) hist_pos--;
            else if (c == 0x100 + 'B' && hist_pos < sh->history.count) hist_pos++;
            else continue;
            if (hist_pos < sh->history.count) strlcpy(line, history_get(&sh->history, hist_pos), LINE_MAX);
            else line[0] = 0;
            e.len = e.pos = (int)strlen(line);
            repaint(&e);
        } else if (c >= 0x20 && c < 0x7F) {
            ch[0] = (char)c;
            insert(&e, ch, 1);
        }
    }
}

void sh_print_history(struct session *ss, struct tty *t)
{
    struct shell *sh = ss->sh;
    for (int i = 0; sh && i < sh->history.count; i++) tprintf(t, "%5d  %s\n", i + 1, history_get(&sh->history, i));
}

void sh_clear_history(struct session *ss)
{
    if (ss->sh) history_clear(&ss->sh->history, ss->user.home);
}

/* Run one command line for a caller that has no session of its own (ssh "exec", init) */
int shell_exec(struct tty *t, char *line)
{
    struct session *ss = kmalloc(sizeof(*ss));
    if (!ss) { tputs(t, "-sh: out of memory\n"); return 1; }
    sh_session_init(ss, t, false);
    sh_exec_text(ss, line, "sh", 0, NULL);
    int r = ss->exiting ? 1 : 0;
    kfree(ss);
    return r;
}

/* Read the next line of a command that is not finished yet (an open if, a quote, a trailing backslash) */
static bool read_command(struct shell *sh)
{
    int acc = 0;
    for (;;) {
        int len = readline(sh, acc ? "> " : sh->prompt);
        if (len == -2) { sh->acc[0] = 0; return true; }       /* Ctrl-C */
        if (len < 0) return false;
        if (!acc && !len) { sh->acc[0] = 0; return true; }
        if (acc + len + 2 > ACC_MAX) {
            tprintf(sh->t, "-sh: command too long (max %d characters)\n", ACC_MAX - 2);
            sh->acc[0] = 0;
            return true;
        }
        if (acc) sh->acc[acc++] = '\n';
        memcpy(sh->acc + acc, sh->line, (size_t)len + 1);
        acc += len;
        if (!acc) { sh->acc[0] = 0; return true; }
        int r = sh_syntax_check(&sh->ss, sh->acc);
        if (r == 1) continue;
        if (r == 2) { sh->ss.status = 2; sh->acc[0] = 0; }
        return true;
    }
}

/* One interactive session for the current user. Returns when the user logs out. A login shell starts in dir
 * instead of home when there is one the user can enter. */
static void session(struct tty *t, bool login, const char *dir)
{
    struct shell *sh = kmalloc(sizeof(*sh));
    if (!sh) { tputs(t, "shell: out of memory\n"); return; }
    memset(sh, 0, sizeof(*sh));
    sh->t = t;
    irq_state_t bgf = arch_irq_save();          /* flags is also written by task_kill() on another core (TF_KILLED) */
    current_task->flags &= (uint8_t)~TF_BG;     /* an interactive session owns its terminal */
    arch_irq_restore(bgf);
    sh_session_init(&sh->ss, t, true);
    sh->ss.sh = sh;
    if (login) {
        if (vfs_chdir(sh->ss.user.home)) vfs_chdir("/");
        tprintf(t, "\nWelcome to MeoOS %s. Type 'help' for a list of commands.\n", C3OS_VERSION);
        struct vstat st;
        if (!vfs_stat("/etc/profile", &st) && st.type == VT_FILE) sh_source_file(&sh->ss, "/etc/profile");
        /* after the profile, which may change the folder; on failure the shell stays where it is */
        if (dir) vfs_chdir(dir);
    }
    history_load(&sh->history, sh->ss.user.home);
    while (!sh->ss.exiting) {
        make_prompt(sh);
        if (sh->t->ansi) set_title(sh);             /* a pty, or ssh with a terminal: never the serial console */
        sh->ss.intr = false;
        if (!read_command(sh)) break;
        if (!sh->acc[0]) continue;
        if (!strchr(sh->acc, '\n')) history_record(&sh->history, sh->acc, sh->ss.user.home);
        sh_exec_text(&sh->ss, sh->acc, "sh", 0, NULL);
    }
    crypto_wipe(sh, sizeof(*sh));               /* logout: the typed lines, the history and the variables go */
    kfree(sh);
}

void shell_run(struct tty *t, bool login) { session(t, login, NULL); }

void shell_run_in(struct tty *t, const char *dir) { session(t, true, dir); }
