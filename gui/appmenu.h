/* appmenu.h - the menus an app declares with win_set_menus() (win.h has the text format), parsed into the
 * fixed table the display server keeps for each window. Pure functions on the caller's memory: no locks, no
 * allocation, also built on the development computer (tools/test-input.sh). */
#pragma once
#include <stdint.h>

/* What an app may declare. What goes beyond a limit is left out; the rest of the description still counts. */
#define APPMENU_MENUS        7      /* menus, "File", "Window" and "Help" included */
#define APPMENU_OWN_MENUS    4      /* of them with any other title: the system's three always have room */
#define APPMENU_OWN_CHARS   34      /* characters of those other titles together, so that the menus fit 800 px */
#define APPMENU_TITLE_CHARS 12      /* characters of one title; a longer one is cut */
#define APPMENU_MENU_ITEMS  20      /* item lines of one menu, separators included */
#define APPMENU_ITEMS       64      /* item lines of all menus together */
#define APPMENU_LABEL       40      /* bytes of an item's label, with the terminating 0 */
#define APPMENU_KEY         16      /* bytes of its shortcut text, with the terminating 0 */
#define APPMENU_TITLE       (APPMENU_TITLE_CHARS * 4 + 1)       /* bytes of a title in UTF-8 */

/* Whether an item can be checked, and whether it is */
enum { APPMENU_NO_CHECK, APPMENU_UNCHECKED, APPMENU_CHECKED };

struct appmenu_item {
    char label[APPMENU_LABEL];
    char key[APPMENU_KEY];          /* shown only: the app (the toolkit) acts on the shortcut itself */
    uint16_t index;                 /* the line's number among all item lines: WIN_EV_MENU reports it */
    uint8_t sep, disabled, check;   /* check: APPMENU_* */
    uint8_t paste;                  /* choosing it is a paste: the label is then the system's own */
};

struct appmenu {
    int nmenus, nitems;
    struct { char title[APPMENU_TITLE]; int first, count; } menus[APPMENU_MENUS];     /* items[first ..] */
    struct appmenu_item items[APPMENU_ITEMS];
};

/* Replace the content of m with the menus of spec. Text is cut between UTF-8 characters, never inside one. */
void appmenu_parse(struct appmenu *m, const char *spec);

/* Which item lines are "Paste" items, one bit each: bit i for items[i] */
uint64_t appmenu_paste_rows(const struct appmenu *m);
_Static_assert(APPMENU_ITEMS <= 64, "one bit per item");

/* A shortcut text with the Leader key in it is shown as the paw followed by the rest ("+S"). That is one that
 * says "Leader..." or "Ctrl+" and a character, Shift or not: Leader counts as Ctrl with a character only
 * (keymap_event_mods). Returns what follows the paw, or NULL: show the text as it is. */
const char *appmenu_leader_text(const char *key);
