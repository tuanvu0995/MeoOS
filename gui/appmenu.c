/* appmenu.c - see appmenu.h */
#include "appmenu.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Copy the n bytes at src into dst (cap bytes), cut between two characters if they do not fit */
static void copy_text(char *dst, size_t cap, const char *src, size_t n)
{
    if (n >= cap) {
        n = cap - 1;
        while (n && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* How many characters the first n bytes of s hold, and at *bytes how many bytes the first `max` of them take */
static int chars(const char *s, size_t n, int max, size_t *bytes)
{
    int count = 0;
    size_t i = 0;
    for (; i < n; i++) {
        if (((uint8_t)s[i] & 0xC0) == 0x80) continue;
        if (count == max) break;
        count++;
    }
    *bytes = i;
    return count;
}

static bool is(const char *line, size_t n, const char *word) { return n == strlen(word) && !memcmp(line, word, n); }

/* A "Paste" item. The system writes its texts: what the user chooses must be what they read, or an app could
 * call it "OK" and read the clipboard. Only the shortcuts that paste somewhere may stay. */
static void make_paste(struct appmenu_item *it)
{
    static const char *const keys[] = { "Ctrl+V", "Ctrl+Shift+V", "Leader+V", "Shift+Insert" };
    bool known = false;
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) known |= !strcmp(it->key, keys[i]);
    if (!known) it->key[0] = 0;
    strcpy(it->label, "Paste");
    it->sep = 0;
    it->paste = 1;
}

/* "label[\tshortcut[\tmark]]": the item line without its leading tab */
static void parse_item(struct appmenu_item *it, const char *line, size_t n)
{
    memset(it, 0, sizeof(*it));
    const char *tab = memchr(line, '\t', n);
    size_t len = tab ? (size_t)(tab - line) : n;
    it->sep = len == 1 && line[0] == '-';
    it->disabled = len > 1 && line[0] == '!';
    if (it->disabled) { line++; len--; n--; }
    copy_text(it->label, sizeof(it->label), line, len);
    if (!tab) return;
    const char *key = tab + 1, *end = line + n;
    const char *tab2 = memchr(key, '\t', (size_t)(end - key));
    copy_text(it->key, sizeof(it->key), key, (size_t)((tab2 ? tab2 : end) - key));
    if (tab2 && end - tab2 == 2 && tab2[1] == 'p') make_paste(it);
    else if (tab2 && end - tab2 == 2) it->check = tab2[1] == 'c' ? APPMENU_CHECKED : tab2[1] == 'u' ? APPMENU_UNCHECKED : APPMENU_NO_CHECK;
}

void appmenu_parse(struct appmenu *m, const char *spec)
{
    m->nmenus = m->nitems = 0;
    int index = 0, own = 0, own_chars = 0;
    int cur = -1;                       /* the menu that takes the item lines, -1: they are left out */
    for (const char *p = spec; *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && p[0] == '\t') {
            if (cur >= 0 && m->menus[cur].count < APPMENU_MENU_ITEMS && m->nitems < APPMENU_ITEMS) {
                struct appmenu_item *it = &m->items[m->nitems++];
                parse_item(it, p + 1, n - 1);
                it->index = (uint16_t)index;
                m->menus[cur].count++;
            }
            index++;                    /* a line that was left out keeps its number */
        } else if (n && p[0] != '@') {  /* "@Name" named the app in older descriptions: nothing shows it */
            cur = -1;
            size_t len;
            int count = chars(p, n, APPMENU_TITLE_CHARS, &len);
            bool system = is(p, len, "File") || is(p, len, "Window") || is(p, len, "Help");
            bool room = m->nmenus < APPMENU_MENUS
                        && (system || (own < APPMENU_OWN_MENUS && own_chars + count <= APPMENU_OWN_CHARS));
            if (room) {
                if (!system) { own++; own_chars += count; }
                cur = m->nmenus++;
                copy_text(m->menus[cur].title, sizeof(m->menus[cur].title), p, len);
                m->menus[cur].first = m->nitems;
                m->menus[cur].count = 0;
            }
        }
        if (!e) break;
        p = e + 1;
    }
}

uint64_t appmenu_paste_rows(const struct appmenu *m)
{
    uint64_t rows = 0;
    for (int i = 0; i < m->nitems; i++) rows |= (uint64_t)m->items[i].paste << i;
    return rows;
}

const char *appmenu_leader_text(const char *key)
{
    if (!strncmp(key, "Leader", 6)) return key + 6;
    if (strncmp(key, "Ctrl+", 5)) return NULL;
    const char *k = key + 5;
    if (!strncmp(k, "Shift+", 6)) k += 6;
    return k[0] && !k[1] ? key + 4 : NULL;
}
