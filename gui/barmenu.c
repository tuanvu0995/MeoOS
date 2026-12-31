/* barmenu.c - see barmenu.h */
#include "barmenu.h"
#include <string.h>

static const char *const NAMES[] = { [BAR_FILE] = "File", [BAR_EDIT] = "Edit", [BAR_VIEW] = "View",
                                     [BAR_WINDOW] = "Window", [BAR_HELP] = "Help" };

static int find(const struct appmenu *m, const char *title)
{
    for (int i = 0; i < m->nmenus; i++)
        if (!strcmp(m->menus[i].title, title)) return i;
    return -1;
}

static void add(struct barmenu *out, int *n, int type, int src, const char *title)
{
    if (*n < BARMENU_MAX) out[(*n)++] = (struct barmenu){ type, src, title };
}

int barmenu_list(const struct appmenu *m, bool desktop, struct barmenu out[BARMENU_MAX])
{
    int n = 0;
    for (int t = BAR_FILE; t <= BAR_VIEW; t++) {
        int i = find(m, NAMES[t]);
        if (i >= 0 || (t == BAR_FILE && !desktop)) add(out, &n, t, i, NAMES[t]);
    }
    for (int i = 0; i < m->nmenus; i++) {
        const char *title = m->menus[i].title;
        bool system = false;
        for (int t = BAR_FILE; t <= BAR_HELP; t++) system = system || (NAMES[t] && !strcmp(title, NAMES[t]));
        if (!system) add(out, &n, BAR_OWN, i, title);
    }
    if (!desktop) {
        add(out, &n, BAR_WINDOW, find(m, NAMES[BAR_WINDOW]), NAMES[BAR_WINDOW]);
        add(out, &n, BAR_HELP, -1, NAMES[BAR_HELP]);
    }
    return n;
}
