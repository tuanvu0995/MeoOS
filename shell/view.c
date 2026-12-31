/* Drawing the coloured line behind the prompt. The screen is remembered (struct assist: bytes and colours), and
 * only what differs is written: an appended character is one byte, a change of colour rewrites the word it
 * belongs to.
 *
 * Everything that is sent: the text; ESC [ 0 m and ESC [ 3x m, ESC [ 4 m, ESC [ 90 m (colours); ESC [ J (clear
 * to the end of the screen); ESC [ n A, ESC [ n B, ESC [ n C, backspace, CR and LF (the cursor). */
#include "edit.h"
#include "utf8.h"

/* The colours are the terminal's own, so its theme decides how they look */
static const char *const colour[] = {
    [HL_PLAIN] = NULL,  [HL_CMD] = "32",      [HL_UNKNOWN] = "31", [HL_STRING] = "33",  [HL_OPERATOR] = "36",
    [HL_VARIABLE] = "35", [HL_PATH] = "4",    [HL_COMMENT] = "34", [HL_HINT] = "90",
};

/* Where byte n of the line is on the screen */
static void place(const struct view_at *at, const char *text, int n, int *row, int *col)
{
    *row = at->start_row;
    *col = at->start_col;
    view_lay(text, n, at->width, row, col);
    if (at->width && *col >= at->width) { (*row)++; *col = 0; }
}

static void move(struct tty *t, struct view_at *at, int row, int col)
{
    if (row < at->row) tprintf(t, "\x1b[%dA", at->row - row);
    if (row > at->row) tprintf(t, "\x1b[%dB", row - at->row);
    if (col != at->col) {
        if (col == at->col - 1) tputs(t, "\b");
        else if (col > at->col) tprintf(t, "\x1b[%dC", col - at->col);
        else {
            tputs(t, "\r");
            if (col) tprintf(t, "\x1b[%dC", col);
        }
    }
    at->row = row;
    at->col = col;
}

static void put(struct tty *t, const char *s, const uint8_t *cls, int from, int to)
{
    uint8_t now = HL_PLAIN;
    while (from < to) {
        int end = from + 1;
        while (end < to && cls[end] == cls[from]) end++;
        if (cls[from] != now) {
            if (now != HL_PLAIN) tputs(t, "\x1b[0m");
            now = cls[from];
            if (colour[now]) tprintf(t, "\x1b[%sm", colour[now]);
        }
        t->write(t, s + from, end - from);
        from = end;
    }
    if (now != HL_PLAIN) tputs(t, "\x1b[0m");
}

/* Does a combining mark start at s[i]? It is drawn over the cell before it. */
static bool combining(const char *s, int i, int n)
{
    uint32_t cp;
    return i < n && utf8_decode(s + i, n - i, &cp) > 0 && utf8_width(cp) == 0;
}

/* Where writing has to start when the first difference is at byte i: at a whole letter, also when the old or
 * the new text has a combining mark there */
static int letter_start(const struct assist *a, int i, int n)
{
    const char *s = a->next;
    while (i > 0) {
        while (i > 0 && i < n && ((uint8_t)s[i] & 0xC0) == 0x80) i--;
        if (!combining(s, i, n) && !combining(a->text, i, a->shown)) break;
        i--;
    }
    return i;
}

void view_draw(struct assist *a, struct tty *t, struct view_at *at, const char *line, int len, int cursor,
               const char *home, bool hint)
{
    char *text = a->next;
    uint8_t *cls = a->next_cls;
    int n = len, row, col;
    memset(text, 0, sizeof(a->next));
    memcpy(text, line, (size_t)len);
    hl_scan(a, line, len, home, hint && cursor == len, cls, &a->word);
    if (hint && cursor == len && a->hint[0]) {
        /* the grey text stays on the row the line ends on, so it never scrolls or wraps the screen */
        int limit = (at->width ? at->width : 80) - 1;
        place(at, text, len, &row, &col);
        int h = (int)strlen(a->hint);
        for (int i = 0; i < h && n < VIEW_MAX; ) {
            uint32_t cp;
            int k = utf8_decode(a->hint + i, h - i, &cp);
            if (k <= 0 || n + k > VIEW_MAX || col + utf8_width(cp) > limit) break;
            col += utf8_width(cp);
            memcpy(text + n, a->hint + i, (size_t)k);
            memset(cls + n, HL_HINT, (size_t)k);
            n += k;
            i += k;
        }
    }
    a->hint_shown = n > len;

    int from = 0;
    while (from < n && from < a->shown && text[from] == a->text[from] && cls[from] == a->cls[from]) from++;
    if (from < n || n != a->shown) {
        bool same_text = n == a->shown && !memcmp(text, a->text, (size_t)n);
        int to = n;
        if (same_text) while (to > from && cls[to - 1] == a->cls[to - 1]) to--;
        from = letter_start(a, from, n);
        place(at, text, from, &row, &col);
        move(t, at, row, col);
        if (!same_text && from < a->shown) tputs(t, "\x1b[J");
        if (from < to) {
            put(t, text, cls, from, to);
            at->row = at->start_row;
            at->col = at->start_col;
            view_lay(text, to, at->width, &at->row, &at->col);
            /* at the end of the text the terminal wraps by itself (shell.c, WRAP); inside it the next row is in
             * use already, and nothing may be written over it */
            if (at->width && at->col >= at->width) { tputs(t, to == n ? WRAP : "\r\n"); at->row++; at->col = 0; }
        }
        memcpy(a->text, text, (size_t)n);
        memcpy(a->cls, cls, (size_t)n);
        a->shown = n;
    }
    place(at, text, cursor, &row, &col);
    move(t, at, row, col);
}
