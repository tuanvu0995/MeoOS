/* Host test for the system-wide shortcuts (gui/hotkeys.c). */
#include <stdio.h>
#include <string.h>
#include "hotkeys.h"
#include "keymap.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void)
{
    const unsigned ca = KM_CTRL | KM_ALT;
    CHECK(hotkey_match(38, 0, true, false) == HOTKEY_LOCK && hotkey_match(38, ca, false, false) == HOTKEY_LOCK);
    CHECK(hotkey_match(14, ca, false, false) == HOTKEY_LOGOUT && hotkey_match(14, 0, true, false) == HOTKEY_NONE);
    CHECK(hotkey_match(57, 0, true, false) == HOTKEY_SEARCH && hotkey_match(57, ca, false, false) == HOTKEY_SEARCH);
    CHECK(hotkey_match(47, KM_SHIFT, true, false) == HOTKEY_CLIPBOARD && hotkey_match(47, ca, false, false) == HOTKEY_CLIPBOARD);
    CHECK(hotkey_match(47, KM_SHIFT | KM_CAPS | KM_NUM, true, false) == HOTKEY_CLIPBOARD);   /* lock keys do not count */
    CHECK(hotkey_match(47, 0, true, false) == HOTKEY_NONE);                           /* Leader+V is left for paste */
    CHECK(hotkey_match(47, KM_CTRL, false, false) == HOTKEY_NONE);                    /* Ctrl+V stays paste */
    CHECK(hotkey_match(47, KM_CTRL | KM_SHIFT, false, false) == HOTKEY_NONE);         /* terminal paste */
    CHECK(hotkey_match(47, KM_SHIFT, false, false) == HOTKEY_NONE);                  /* a capital V */
    CHECK(hotkey_match(57, KM_SHIFT, true, false) == HOTKEY_NONE);
    CHECK(hotkey_match(47, ca | KM_SHIFT, false, false) == HOTKEY_NONE);
    CHECK(hotkey_match(99, 0, false, false) == HOTKEY_SHOT_BAR && hotkey_match(99, KM_CTRL, false, false) == HOTKEY_NONE);
    CHECK(hotkey_match(4, KM_SHIFT, true, false) == HOTKEY_SHOT_SCREEN && hotkey_match(4, ca | KM_SHIFT, false, false) == HOTKEY_SHOT_SCREEN);
    CHECK(hotkey_match(5, KM_SHIFT, true, false) == HOTKEY_SHOT_AREA && hotkey_match(6, KM_SHIFT, true, false) == HOTKEY_SHOT_BAR);
    CHECK(hotkey_match(4, KM_SHIFT, false, false) == HOTKEY_NONE);                   /* '#' */
    CHECK(hotkey_match(4, 0, true, false) == HOTKEY_DOCK_1 + 2);                      /* without Shift: the dock */
    CHECK(hotkey_match(4, KM_SHIFT, true, true) == HOTKEY_IGNORED);                   /* never behind a locked screen */
    CHECK(hotkey_match(47, 0, false, false) == HOTKEY_NONE);
    CHECK(hotkey_match(47, KM_SHIFT, true, true) == HOTKEY_IGNORED && hotkey_match(38, ca, false, true) == HOTKEY_IGNORED);
    CHECK(hotkey_match(30, 0, false, true) == HOTKEY_NONE);                           /* typing on the lock screen */
    CHECK(hotkey_match(28, 0, true, false) == HOTKEY_TERMINAL && hotkey_match(96, 0, true, false) == HOTKEY_TERMINAL);
    CHECK(hotkey_match(17, 0, true, false) == HOTKEY_CLOSE && hotkey_match(16, 0, true, false) == HOTKEY_QUIT);
    CHECK(hotkey_match(2, 0, true, false) == HOTKEY_DOCK_1 && hotkey_match(10, 0, true, false) == HOTKEY_DOCK_9);
    CHECK(hotkey_match(11, 0, true, false) == HOTKEY_NONE);                           /* 0 is not a cell */
    CHECK(hotkey_match(105, KM_CTRL, true, false) == HOTKEY_HALF_LEFT && hotkey_match(106, KM_CTRL, true, false) == HOTKEY_HALF_RIGHT);
    CHECK(hotkey_match(103, KM_CTRL, true, false) == HOTKEY_MAXIMIZE && hotkey_match(108, KM_CTRL, true, false) == HOTKEY_RESTORE);
    CHECK(hotkey_match(32, KM_SHIFT, true, false) == HOTKEY_DESKTOP);
    CHECK(hotkey_match(32, 0, true, false) == HOTKEY_NONE);                           /* Leader+D is the app's */
    CHECK(hotkey_match(46, 0, true, false) == HOTKEY_NONE);                           /* Leader+C is the app's */
    CHECK(hotkey_match(17, KM_SHIFT, true, false) == HOTKEY_CLOSE_WINDOW && hotkey_match(105, 0, true, false) == HOTKEY_NONE);
    CHECK(hotkey_match(17, KM_CTRL, false, false) == HOTKEY_NONE);                    /* Ctrl+W is the app's */
    CHECK(hotkey_match(17, 0, true, true) == HOTKEY_IGNORED);
    CHECK(hotkey_match(50, 0, true, false) == HOTKEY_MINIMIZE && hotkey_match(49, 0, true, false) == HOTKEY_NEW_WINDOW);
    CHECK(hotkey_match(68, 0, false, false) == HOTKEY_MENU && hotkey_match(68, KM_SHIFT, false, false) == HOTKEY_NONE);
    CHECK(hotkey_match(15, 0, true, false) == HOTKEY_SWITCH && hotkey_match(15, KM_SHIFT, true, false) == HOTKEY_SWITCH_BACK);
    CHECK(hotkey_match(15, ca, false, false) == HOTKEY_SWITCH && hotkey_match(15, ca | KM_SHIFT, false, false) == HOTKEY_SWITCH_BACK);
    CHECK(hotkey_match(15, 0, false, false) == HOTKEY_NONE && hotkey_match(15, KM_ALT, false, false) == HOTKEY_NONE);
    CHECK(hotkey_match(15, KM_CTRL, true, false) == HOTKEY_NONE && hotkey_match(15, 0, true, true) == HOTKEY_IGNORED);
    /* the user's own keys */
    char text[16];
    hotkey_label(HOTKEY_MAXIMIZE, text, sizeof(text));
    CHECK(!strcmp(text, "Leader+Ctrl+Up"));
    hotkey_config("close=0:45;minimize=0:0;search=2:37;nonsense=0:1;quit=9:3;lock=0:38x");
    CHECK(hotkey_match(45, 0, true, false) == HOTKEY_CLOSE && hotkey_match(17, 0, true, false) == HOTKEY_NONE);
    CHECK(hotkey_match(50, 0, true, false) == HOTKEY_NONE && hotkey_match(0, 0, true, false) == HOTKEY_NONE);
    CHECK(hotkey_match(37, KM_CTRL, true, false) == HOTKEY_SEARCH && hotkey_match(57, 0, true, false) == HOTKEY_NONE);
    CHECK(hotkey_match(57, ca, false, false) == HOTKEY_SEARCH);                       /* the Ctrl+Alt form stays */
    CHECK(hotkey_match(16, 0, true, false) == HOTKEY_QUIT && hotkey_match(38, 0, true, false) == HOTKEY_LOCK);  /* bad entries */
    CHECK(hotkey_match(45, 0, true, true) == HOTKEY_IGNORED);
    hotkey_label(HOTKEY_CLOSE, text, sizeof(text));
    CHECK(!strcmp(text, "Leader+X"));
    hotkey_label(HOTKEY_MINIMIZE, text, sizeof(text));
    CHECK(!text[0]);
    hotkey_config("");
    CHECK(hotkey_match(17, 0, true, false) == HOTKEY_CLOSE && hotkey_match(50, 0, true, false) == HOTKEY_MINIMIZE);
    printf("hotkeys: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
