/* vi: a small modal editor in the spirit of the original.
 * Normal mode:  h j k l / arrows, 0 $ w b, gg G, Ctrl-F Ctrl-B, i a I A o O, x, dd, yy, p P, J,
 *               /text, n, ZZ
 * Command line: :w  :w name  :q  :q!  :wq  :x  :<line number> */
#include "cmdio.h"
#include "kernel.h"
#include "shell.h"
#include "vfs.h"
#include "pathbuf.h"

#define MAX_LINES 2000
#define LINE_CAP  256

enum { K_UP = 1000, K_DOWN, K_RIGHT, K_LEFT, K_PGUP, K_PGDN, K_HOME, K_END, K_DEL };

struct vi {
    struct tty *t;
    char **lines;
    int n;
    int cx, cy, top, left;
    int rows, cols;
    bool dirty, insert, quit, redraw, redraw_line;
    char path[VPATH_MAX];
    char msg[80];
    char search[48];
    char *yank;
    int pending;            /* a key read ahead while decoding an escape sequence, or -1 */
};

static char *dup_str(const char *s, int len)
{
    char *p = kmalloc((size_t)len + 1);
    if (p) { memcpy(p, s, (size_t)len); p[len] = 0; }
    return p;
}

static bool insert_line(struct vi *v, int at, const char *s, int len)
{
    if (v->n >= MAX_LINES) { strlcpy(v->msg, "Too many lines", sizeof(v->msg)); return false; }
    char *p = dup_str(s, len);
    if (!p) { strlcpy(v->msg, "Out of memory", sizeof(v->msg)); return false; }
    memmove(&v->lines[at + 1], &v->lines[at], (size_t)(v->n - at) * sizeof(char *));
    v->lines[at] = p;
    v->n++;
    return true;
}

static void delete_line(struct vi *v, int at)
{
    kfree(v->lines[at]);
    memmove(&v->lines[at], &v->lines[at + 1], (size_t)(v->n - at - 1) * sizeof(char *));
    v->n--;
    if (!v->n) insert_line(v, 0, "", 0);
}

static bool replace_line(struct vi *v, int at, const char *s, int len)
{
    char *p = dup_str(s, len);
    if (!p) { strlcpy(v->msg, "Out of memory", sizeof(v->msg)); return false; }
    kfree(v->lines[at]);
    v->lines[at] = p;
    return true;
}

static void load(struct vi *v)
{
    char buf[128], line[LINE_CAP];
    int len = 0, n, fd = sh_open(v->path, VO_READ);
    if (fd == VE_NOENT) { ksnprintf(v->msg, sizeof(v->msg), "\"%s\" [New File]", v->path); }
    else if (fd < 0) { ksnprintf(v->msg, sizeof(v->msg), "\"%s\" %s", v->path, vfs_strerror(fd)); }
    else {
        while ((n = vfs_read(fd, buf, sizeof(buf))) > 0) {
            for (int i = 0; i < n; i++) {
                if (buf[i] == '\n' || len == LINE_CAP - 1) {
                    if (!insert_line(v, v->n, line, len)) { n = 0; break; }
                    len = 0;
                    if (buf[i] == '\n') continue;
                }
                if (buf[i] != '\r') line[len++] = buf[i];
            }
            if (!n) break;
        }
        if (len) insert_line(v, v->n, line, len);
        vfs_close(fd);
        if (!v->msg[0]) ksnprintf(v->msg, sizeof(v->msg), "\"%s\" %dL", v->path, v->n);
    }
    if (!v->n) insert_line(v, 0, "", 0);
}

static bool save(struct vi *v)
{
    int fd = sh_open(v->path, VO_WRITE | VO_CREAT | VO_TRUNC), r = 0;
    if (fd < 0) { ksnprintf(v->msg, sizeof(v->msg), "\"%s\" %s", v->path, vfs_strerror(fd)); return false; }
    for (int i = 0; i < v->n && r >= 0; i++) {
        r = vfs_write(fd, v->lines[i], (uint32_t)strlen(v->lines[i]));
        if (r >= 0) r = vfs_write(fd, "\n", 1);
    }
    if (r >= 0) r = vfs_fsync(fd);             /* ":w" means written */
    int c = vfs_close(fd);
    if (r < 0 || c < 0) { ksnprintf(v->msg, sizeof(v->msg), "Write error: %s", vfs_strerror(r < 0 ? r : c)); return false; }
    v->dirty = false;
    ksnprintf(v->msg, sizeof(v->msg), "\"%s\" %dL written", v->path, v->n);
    return true;
}

/* ---- terminal ---- */
static bool wait_key(struct vi *v, int ms)
{
    for (int i = 0; i < ms / 5 && !v->t->avail(v->t); i++) task_sleep(5);
    return v->t->avail(v->t) > 0;
}

static int read_key(struct vi *v)
{
    struct tty *t = v->t;
    int c = v->pending;
    v->pending = -1;
    if (c < 0) c = tty_getc(t);
    if (c != 0x1B || !wait_key(v, 40)) return c;
    c = tty_getc(t);
    if (c != '[') { v->pending = c; return 0x1B; }      /* a plain Esc followed by another key */
    int num = 0;
    for (;;) {
        if (!wait_key(v, 40)) return 0x1B;
        c = tty_getc(t);
        if (c >= '0' && c <= '9') { num = num * 10 + (c - '0'); continue; }
        break;
    }
    switch (c) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    case '~': return num == 3 ? K_DEL : num == 5 ? K_PGUP : num == 6 ? K_PGDN : num == 1 ? K_HOME : num == 4 ? K_END : 0;
    default: return 0;
    }
}

/* Ask the terminal for its size; fall back to 80x24 */
static void get_size(struct vi *v)
{
    struct tty *t = v->t;
    int rows = 0, cols = 0, *cur = &rows;
    v->rows = 23; v->cols = 80;
    tputs(t, "\x1b[999;999H\x1b[6n");
    if (!wait_key(v, 300)) return;
    for (int i = 0; i < 16 && wait_key(v, 50); i++) {
        int c = tty_getc(t);
        if (c >= '0' && c <= '9') *cur = *cur * 10 + (c - '0');
        else if (c == ';') cur = &cols;
        else if (c == 'R') break;
    }
    if (rows >= 4 && cols >= 20) { v->rows = rows - 1; v->cols = cols > 200 ? 200 : cols; }
}

static void draw_row(struct vi *v, int row)
{
    char out[204];
    int y = v->top + row, n = 0;
    if (y < v->n) {
        const char *s = v->lines[y];
        int len = (int)strlen(s);
        for (int x = v->left; x < len && n < v->cols; x++) {
            char c = s[x];
            out[n++] = (c >= 0x20 && c < 0x7F) ? c : c == '\t' ? ' ' : '?';
        }
    } else {
        out[n++] = '~';
    }
    out[n] = 0;
    tprintf(v->t, "\x1b[%d;1H\x1b[K%s", row + 1, out);
}

static void draw_status(struct vi *v)
{
    char pos[32];
    ksnprintf(pos, sizeof(pos), "%d,%d", v->cy + 1, v->cx + 1);
    tprintf(v->t, "\x1b[%d;1H\x1b[K%s%s  %s%s", v->rows + 1, v->insert ? "-- INSERT -- " : "", v->msg,
            v->dirty ? "[+] " : "", pos);
}

static void fix_cursor(struct vi *v)
{
    if (v->cy >= v->n) v->cy = v->n - 1;
    if (v->cy < 0) v->cy = 0;
    int len = (int)strlen(v->lines[v->cy]);
    int max = v->insert ? len : (len ? len - 1 : 0);
    if (v->cx > max) v->cx = max;
    if (v->cx < 0) v->cx = 0;
    int top = v->top, left = v->left;
    if (v->cy < v->top) v->top = v->cy;
    if (v->cy >= v->top + v->rows) v->top = v->cy - v->rows + 1;
    if (v->cx < v->left) v->left = v->cx;
    if (v->cx >= v->left + v->cols) v->left = v->cx - v->cols + 1;
    if (top != v->top || left != v->left) v->redraw = true;
}

static void refresh(struct vi *v)
{
    fix_cursor(v);
    if (v->redraw) { for (int r = 0; r < v->rows; r++) draw_row(v, r); }
    else if (v->redraw_line) draw_row(v, v->cy - v->top);
    v->redraw = v->redraw_line = false;
    draw_status(v);
    tprintf(v->t, "\x1b[%d;%dH", v->cy - v->top + 1, v->cx - v->left + 1);
}

/* Read a ':' or '/' line on the status row. Returns the length or -1 if cancelled. */
static int ask(struct vi *v, char lead, char *buf, int max)
{
    struct tty *t = v->t;
    int len = 0;
    tprintf(t, "\x1b[%d;1H\x1b[K%c", v->rows + 1, lead);
    for (;;) {
        int c = tty_getc(t);
        if (c == '\r' || c == '\n') { buf[len] = 0; return len; }
        if (c == 0x1B || c < 0) return -1;
        if (c == 0x7F || c == 0x08) {
            if (!len) return -1;
            len--;
            tputs(t, "\b \b");
        } else if (c >= 0x20 && c < 0x7F && len < max - 1) {
            buf[len++] = (char)c;
            char ch = (char)c;
            t->write(t, &ch, 1);
        }
    }
}

/* ---- editing ---- */
static void insert_char(struct vi *v, char c)
{
    char buf[LINE_CAP];
    const char *s = v->lines[v->cy];
    int len = (int)strlen(s);
    if (len >= LINE_CAP - 1) { strlcpy(v->msg, "Line too long", sizeof(v->msg)); return; }
    memcpy(buf, s, (size_t)v->cx);
    buf[v->cx] = c;
    memcpy(buf + v->cx + 1, s + v->cx, (size_t)(len - v->cx));
    if (replace_line(v, v->cy, buf, len + 1)) { v->cx++; v->dirty = true; v->redraw_line = true; }
}

static void delete_char(struct vi *v, int x)
{
    char buf[LINE_CAP];
    const char *s = v->lines[v->cy];
    int len = (int)strlen(s);
    if (x < 0 || x >= len) return;
    memcpy(buf, s, (size_t)x);
    memcpy(buf + x, s + x + 1, (size_t)(len - x - 1));
    if (replace_line(v, v->cy, buf, len - 1)) { v->dirty = true; v->redraw_line = true; }
}

static void split_line(struct vi *v)
{
    const char *s = v->lines[v->cy];
    int len = (int)strlen(s);
    if (!insert_line(v, v->cy + 1, s + v->cx, len - v->cx)) return;
    replace_line(v, v->cy, v->lines[v->cy], v->cx);
    v->cy++;
    v->cx = 0;
    v->dirty = v->redraw = true;
}

/* Append line y+1 to line y */
static void join_lines(struct vi *v, int y, bool space)
{
    char buf[LINE_CAP];
    if (y + 1 >= v->n) return;
    int a = (int)strlen(v->lines[y]), b = (int)strlen(v->lines[y + 1]);
    bool sp = space && a && b;
    if (a + b + (sp ? 1 : 0) >= LINE_CAP) { strlcpy(v->msg, "Line too long", sizeof(v->msg)); return; }
    memcpy(buf, v->lines[y], (size_t)a);
    if (sp) buf[a] = ' ';
    memcpy(buf + a + (sp ? 1 : 0), v->lines[y + 1], (size_t)b);
    if (!replace_line(v, y, buf, a + b + (sp ? 1 : 0))) return;
    delete_line(v, y + 1);
    v->cy = y;
    v->cx = a;
    v->dirty = v->redraw = true;
}

static void yank_line(struct vi *v)
{
    kfree(v->yank);
    v->yank = dup_str(v->lines[v->cy], (int)strlen(v->lines[v->cy]));
}

static void find_next(struct vi *v)
{
    if (!v->search[0]) return;
    for (int i = 0; i <= v->n; i++) {
        int y = (v->cy + i) % v->n;
        const char *s = v->lines[y];
        const char *from = i == 0 ? s + (s[v->cx] ? v->cx + 1 : v->cx) : s;
        const char *hit = strstr(from, v->search);
        if (!hit) continue;
        v->cy = y;
        v->cx = (int)(hit - s);
        return;
    }
    ksnprintf(v->msg, sizeof(v->msg), "Pattern not found: %s", v->search);
}

static void command(struct vi *v)
{
    PATH_BUF(cmd);
    uint32_t line;
    if (!cmd || ask(v, ':', cmd, VPATH_MAX) <= 0) return;
    if (parse_u32(cmd, &line)) { v->cy = line ? (int)line - 1 : 0; v->cx = 0; return; }
    if (!strncmp(cmd, "w ", 2)) { strlcpy(v->path, cmd + 2, sizeof(v->path)); save(v); return; }
    if (!strcmp(cmd, "w")) { save(v); return; }
    if (!strcmp(cmd, "wq") || !strcmp(cmd, "x")) { if (!v->dirty || save(v)) v->quit = true; return; }
    if (!strcmp(cmd, "q!")) { v->quit = true; return; }
    if (!strcmp(cmd, "q")) {
        if (v->dirty) strlcpy(v->msg, "No write since last change (add ! to override)", sizeof(v->msg));
        else v->quit = true;
        return;
    }
    ksnprintf(v->msg, sizeof(v->msg), "Not an editor command: %s", cmd);
}

static bool is_word(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

static void normal_key(struct vi *v, int k)
{
    const char *s = v->lines[v->cy];
    int len = (int)strlen(s);
    switch (k) {
    case 'h': case K_LEFT: case 0x08: case 0x7F: v->cx--; break;
    case 'l': case K_RIGHT: case ' ': v->cx++; break;
    case 'j': case K_DOWN: case '\r': v->cy++; break;
    case 'k': case K_UP: v->cy--; break;
    case '0': case K_HOME: v->cx = 0; break;
    case '$': case K_END: v->cx = len; break;
    case 'w':
        while (v->cx < len && is_word(s[v->cx])) v->cx++;
        while (v->cx < len && !is_word(s[v->cx])) v->cx++;
        if (v->cx >= len && v->cy + 1 < v->n) { v->cy++; v->cx = 0; }
        break;
    case 'b':
        if (v->cx == 0 && v->cy > 0) { v->cy--; v->cx = (int)strlen(v->lines[v->cy]); break; }
        while (v->cx > 0 && !is_word(s[v->cx - 1])) v->cx--;
        while (v->cx > 0 && is_word(s[v->cx - 1])) v->cx--;
        break;
    case 'G': v->cy = v->n - 1; break;
    case 'g': if (read_key(v) == 'g') { v->cy = 0; v->cx = 0; } break;
    case 0x06: case K_PGDN: v->cy += v->rows - 1; break;
    case 0x02: case K_PGUP: v->cy -= v->rows - 1; break;
    case 'i': v->insert = true; break;
    case 'I': v->insert = true; v->cx = 0; break;
    case 'a': v->insert = true; if (len) v->cx++; break;
    case 'A': v->insert = true; v->cx = len; break;
    case 'o':
        if (insert_line(v, v->cy + 1, "", 0)) { v->cy++; v->cx = 0; v->insert = true; v->dirty = v->redraw = true; }
        break;
    case 'O':
        if (insert_line(v, v->cy, "", 0)) { v->cx = 0; v->insert = true; v->dirty = v->redraw = true; }
        break;
    case 'x': case K_DEL: delete_char(v, v->cx); break;
    case 'J': join_lines(v, v->cy, true); break;
    case 'd':
        if (read_key(v) == 'd') { yank_line(v); delete_line(v, v->cy); v->dirty = v->redraw = true; }
        break;
    case 'y':
        if (read_key(v) == 'y') { yank_line(v); strlcpy(v->msg, "1 line yanked", sizeof(v->msg)); }
        break;
    case 'p': case 'P':
        if (v->yank && insert_line(v, v->cy + (k == 'p'), v->yank, (int)strlen(v->yank))) {
            if (k == 'p') v->cy++;
            v->cx = 0;
            v->dirty = v->redraw = true;
        }
        break;
    case '/':
        if (ask(v, '/', v->search, sizeof(v->search)) > 0) find_next(v);
        break;
    case 'n': find_next(v); break;
    case 'Z': if (read_key(v) == 'Z' && (!v->dirty || save(v))) v->quit = true; break;
    case ':': command(v); break;
    case 0x0C: v->redraw = true; break;
    default: break;
    }
}

static void insert_key(struct vi *v, int k)
{
    switch (k) {
    case 0x1B: v->insert = false; if (v->cx) v->cx--; break;
    case '\r': case '\n': split_line(v); break;
    case 0x7F: case 0x08:
        if (v->cx) { v->cx--; delete_char(v, v->cx); }
        else if (v->cy) join_lines(v, v->cy - 1, false);
        break;
    case K_LEFT: v->cx--; break;
    case K_RIGHT: v->cx++; break;
    case K_UP: v->cy--; break;
    case K_DOWN: v->cy++; break;
    case K_DEL: delete_char(v, v->cx); break;
    case '\t': insert_char(v, ' '); insert_char(v, ' '); insert_char(v, ' '); insert_char(v, ' '); break;
    default: if (k >= 0x20 && k < 0x7F) insert_char(v, (char)k); break;
    }
}

int cmd_vi(struct tty *t, int argc, char **argv)
{
    if (argc != 2) return -2;
    if (t != t->term) { tputs(t->term, "vi: output is not a terminal\n"); return -1; }
    struct vi *v = kmalloc(sizeof(*v));
    char **lines = kmalloc(MAX_LINES * sizeof(char *));
    if (!v || !lines) { kfree(v); kfree(lines); tputs(t, "vi: out of memory\n"); return -1; }
    memset(v, 0, sizeof(*v));
    v->t = t;
    v->pending = -1;
    v->lines = lines;
    strlcpy(v->path, argv[1], sizeof(v->path));
    load(v);
    /* draw on the alternate screen, so that what was on the terminal is there again afterwards; a terminal
     * without one ignores the two sequences. Not when the input is a pipe: nobody is looking then. */
    bool alternate = !t->pipe;
    if (alternate) tputs(t, "\x1b[?1049h");
    get_size(v);
    tputs(t, "\x1b[2J");
    v->redraw = true;
    while (!v->quit) {
        refresh(v);
        v->msg[0] = 0;
        int k = read_key(v);
        if (k < 0) break;               /* the terminal went away */
        if (v->insert) insert_key(v, k); else normal_key(v, k);
    }
    tputs(t, "\x1b[2J\x1b[H");
    if (alternate) tputs(t, "\x1b[?1049l");
    for (int i = 0; i < v->n; i++) kfree(v->lines[i]);
    kfree(v->yank);
    kfree(lines);
    kfree(v);
    return 0;
}
