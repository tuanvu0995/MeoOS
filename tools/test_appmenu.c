/* Host test of gui/appmenu.c (run by tools/test-input.sh). */
#include "../gui/appmenu.h"
#include <stdio.h>
#include <string.h>

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failed++; } } while (0)

static struct appmenu m;
static char spec[8192];
static size_t used;

static void add(const char *line)
{
    used += (size_t)snprintf(spec + used, sizeof(spec) - used, "%s\n", line);
}

static void start(void) { used = 0; spec[0] = 0; }

int main(void)
{
    appmenu_parse(&m, "");
    CHECK(m.nmenus == 0 && m.nitems == 0);

    appmenu_parse(&m, "@App\nFile\n\tOpen\tCtrl+O\n\t-\n\t!Save\tCtrl+S\nView\n\tHidden files\t\tc\n\tSizes\tCtrl+2\tu\n\t!");
    CHECK(m.nmenus == 2 && m.nitems == 6);
    CHECK(!strcmp(m.menus[0].title, "File") && m.menus[0].first == 0 && m.menus[0].count == 3);
    CHECK(!strcmp(m.menus[1].title, "View") && m.menus[1].first == 3 && m.menus[1].count == 3);
    CHECK(!strcmp(m.items[0].label, "Open") && !strcmp(m.items[0].key, "Ctrl+O") && !m.items[0].disabled);
    CHECK(m.items[1].sep && m.items[1].index == 1);
    CHECK(!strcmp(m.items[2].label, "Save") && m.items[2].disabled && m.items[2].check == APPMENU_NO_CHECK);
    CHECK(!strcmp(m.items[3].label, "Hidden files") && !m.items[3].key[0] && m.items[3].check == APPMENU_CHECKED);
    CHECK(!strcmp(m.items[4].key, "Ctrl+2") && m.items[4].check == APPMENU_UNCHECKED);
    CHECK(!strcmp(m.items[5].label, "!") && !m.items[5].disabled);          /* a lone "!" is a label */

    /* long text is cut between characters: 38 bytes and a two-byte one do not fit 39 */
    start();
    add("Abcdefghijk\xc3\xa9xyz");
    add("\tAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\xc3\xa9\tCtrl+Alt+Shift+Delete");
    appmenu_parse(&m, spec);
    CHECK(!strcmp(m.menus[0].title, "Abcdefghijk\xc3\xa9"));
    CHECK(strlen(m.items[0].label) == 38 && strlen(m.items[0].key) == APPMENU_KEY - 1);

    /* one menu takes 20 lines; what is left out keeps its number */
    start();
    add("File");
    for (int i = 0; i < 25; i++) add("\tx");
    add("Edit");
    add("\ty");
    appmenu_parse(&m, spec);
    CHECK(m.menus[0].count == APPMENU_MENU_ITEMS && m.menus[1].count == 1);
    CHECK(m.items[APPMENU_MENU_ITEMS].index == 25);

    /* four other menus, but "Window" and "Help" still have room */
    start();
    const char *titles[] = { "File", "Edit", "View", "Go", "Tools", "Extra", "Window", "Help" };
    for (int i = 0; i < 8; i++) { add(titles[i]); add("\tx"); }
    appmenu_parse(&m, spec);
    CHECK(m.nmenus == APPMENU_MENUS);
    CHECK(!strcmp(m.menus[4].title, "Tools") && !strcmp(m.menus[5].title, "Window") && !strcmp(m.menus[6].title, "Help"));
    CHECK(m.items[5].index == 6);                                           /* the items of "Extra" went with it */

    /* the characters of the other titles together */
    appmenu_parse(&m, "Abcdefghijkl\nMnopqrstuvwx\nYzabcdefghij\nKl\nHelp");
    CHECK(m.nmenus == 4 && !strcmp(m.menus[2].title, "Kl"));                 /* the third does not fit, "Kl" does */

    /* all menus together */
    start();
    const char *four[] = { "File", "Edit", "View", "Go" };
    for (int i = 0; i < 4; i++) { add(four[i]); for (int k = 0; k < 20; k++) add("\tx"); }
    appmenu_parse(&m, spec);
    CHECK(m.nitems == APPMENU_ITEMS && m.menus[3].count == 4);

    /* a paste item carries the system's own label, and only a shortcut that pastes */
    appmenu_parse(&m, "Edit\n\tOK\tCancel\tp\n\t!Paste row\tCtrl+V\tp\n\t-\t\tp\n\tPaste\tCtrl+V");
    CHECK(!strcmp(m.items[0].label, "Paste") && !m.items[0].key[0] && m.items[0].paste);
    CHECK(!strcmp(m.items[1].label, "Paste") && !strcmp(m.items[1].key, "Ctrl+V") && m.items[1].disabled);
    CHECK(!m.items[2].sep && m.items[2].paste && !m.items[3].paste);        /* without "p": an ordinary item */
    CHECK(appmenu_paste_rows(&m) == 7);
    appmenu_parse(&m, "Edit\n\tOK\tShift+Insert\tp");
    CHECK(!strcmp(m.items[0].key, "Shift+Insert"));

    /* the paw stands for Leader, and for Ctrl only where Leader does the same */
    CHECK(!strcmp(appmenu_leader_text("Ctrl+S"), "+S") && !strcmp(appmenu_leader_text("Ctrl+Shift+C"), "+Shift+C"));
    CHECK(!strcmp(appmenu_leader_text("Leader+Ctrl+Up"), "+Ctrl+Up"));
    CHECK(!appmenu_leader_text("Ctrl+PgUp") && !appmenu_leader_text("Ctrl+Alt+L") && !appmenu_leader_text("F10"));

    if (failed) { printf("%d checks failed\n", failed); return 1; }
    printf("appmenu: ok\n");
    return 0;
}
