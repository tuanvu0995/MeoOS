/* hotkeys.h - the system-wide shortcuts, in one table. The display server asks before a key goes to the
 * input method or to a window. Pure, so tools/test_hotkeys.c checks it on the host.
 *
 *   Leader+L, Ctrl+Alt+L              lock the screen
 *   Ctrl+Alt+Backspace                log out
 *   Leader+Space, Ctrl+Alt+Space      quick search
 *   Leader+Shift+V, Ctrl+Alt+V        clipboard history
 *   Leader+Enter                      open Terminal
 *   Leader+W, Leader+Q                close the window, quit the app
 *   Leader+Shift+W                    close the window, where Leader+W closes a tab (the display server decides)
 *   Leader+1 ... Leader+9             the app in that place of the dock
 *   Leader+Ctrl+Left, Right           the left or right half of the screen
 *   Leader+Ctrl+Up, Down              maximise, restore
 *   Leader+Shift+D                    show the desktop
 *   Leader+M, Leader+N                minimise the window, a new window of the app (where it has one)
 *   PrtSc, Leader+Shift+5             screenshot: open the Capture app's bar
 *   Leader+Shift+3, Leader+Shift+4    screenshot of the whole screen at once, of an area
 *   Ctrl+Alt+Shift+3, 4, 5            the same three
 *   F10                               open the first menu of the top bar (the Terminal keeps the key)
 *   Leader+Tab, Leader+Shift+Tab      the window switcher, forwards or backwards
 *   Ctrl+Alt+Tab, +Shift              the same
 *
 * Leader is the logo key of the keyboard, or Alt if the user chose it; which physical key it is, is decided by
 * the caller. The Ctrl+Alt forms are for hosts that keep the logo key for themselves when MeoOS runs in a
 * virtual machine. Leader alone (a tap) and Leader with a drag are the display server's own.
 *
 * The user can give other keys to the actions of the table in gui/hotkeys.c (System Settings > Keyboard, the
 * setting keyboard.shortcuts): "name=mods:code;..." with only the changed actions, mods the KM_SHIFT, KM_CTRL and
 * KM_ALT bits held beside Leader, code the evdev code, 0:0 for no shortcut. The Ctrl+Alt forms, PrtSc, F10, log
 * out, the switcher, the dock's digits and Leader+Shift+W are fixed. */
#pragma once
#include <stdbool.h>

enum hotkey {
    HOTKEY_NONE,        /* not a shortcut: handle the key as usual */
    HOTKEY_IGNORED,     /* a shortcut that does nothing now: drop the key */
    HOTKEY_LOCK,
    HOTKEY_LOGOUT,
    HOTKEY_SEARCH,
    HOTKEY_CLIPBOARD,
    HOTKEY_MENU,
    HOTKEY_TERMINAL,
    HOTKEY_CLOSE,
    HOTKEY_CLOSE_WINDOW,        /* the app's own key but beside a "Close tab" item */
    HOTKEY_QUIT,
    HOTKEY_HALF_LEFT,
    HOTKEY_HALF_RIGHT,
    HOTKEY_MAXIMIZE,
    HOTKEY_RESTORE,
    HOTKEY_DESKTOP,
    HOTKEY_MINIMIZE,
    HOTKEY_NEW_WINDOW,  /* the app's own key where it has no second window */
    HOTKEY_DOCK_1,      /* HOTKEY_DOCK_1 + n - 1 is Leader+n, n up to 9 */
    HOTKEY_DOCK_9 = HOTKEY_DOCK_1 + 8,
    HOTKEY_SHOT_BAR,
    HOTKEY_SHOT_SCREEN,
    HOTKEY_SHOT_AREA,
    HOTKEY_SWITCH,      /* the window switcher, to the window used before */
    HOTKEY_SWITCH_BACK,
};

/* `code` is the evdev code of a key that went down, `mods` the KM_* bits of keymap.h, `leader` whether
 * a Leader key is held, `shielded` whether the login or lock screen is up: there no shortcut acts, so that
 * a passer-by can neither end a locked session nor look into it. */
enum hotkey hotkey_match(int code, unsigned mods, bool leader, bool shielded);

/* Take the user's keys (the text of keyboard.shortcuts); "" or NULL: every action has its own. */
void hotkey_config(const char *text);

/* The shortcut of an action as a menu writes it ("Leader+Ctrl+Up"); empty when it has none or does not fit. */
void hotkey_label(enum hotkey k, char *out, int cap);
