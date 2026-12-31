/* The system-wide shortcuts (include/hotkeys.h). */
#include "hotkeys.h"
#include "keymap.h"

enum {                                          /* Linux evdev key codes */
    CODE_3 = 4, CODE_4 = 5, CODE_5 = 6, CODE_SYSRQ = 99,
    CODE_1 = 2, CODE_9 = 10, CODE_BACKSPACE = 14, CODE_Q = 16, CODE_W = 17, CODE_ENTER = 28, CODE_D = 32, CODE_TAB = 15,
    CODE_F10 = 68, CODE_N = 49, CODE_M = 50,
    CODE_L = 38, CODE_V = 47, CODE_SPACE = 57, CODE_KP_ENTER = 96, CODE_UP = 103, CODE_LEFT = 105,
    CODE_RIGHT = 106, CODE_DOWN = 108,
};

/* The window and app shortcuts: Leader with exactly the modifiers named, so that apps keep the rest. */
static enum hotkey leader_shortcut(int code, unsigned held)
{
    if (held == 0) {
        if (code == CODE_ENTER || code == CODE_KP_ENTER) return HOTKEY_TERMINAL;
        if (code == CODE_W) return HOTKEY_CLOSE;
        if (code == CODE_Q) return HOTKEY_QUIT;
        if (code == CODE_M) return HOTKEY_MINIMIZE;
        if (code == CODE_N) return HOTKEY_NEW_WINDOW;
        if (code >= CODE_1 && code <= CODE_9) return (enum hotkey)(HOTKEY_DOCK_1 + (code - CODE_1));
    }
    if (held == KM_CTRL) {
        if (code == CODE_LEFT) return HOTKEY_HALF_LEFT;
        if (code == CODE_RIGHT) return HOTKEY_HALF_RIGHT;
        if (code == CODE_UP) return HOTKEY_MAXIMIZE;
        if (code == CODE_DOWN) return HOTKEY_RESTORE;
    }
    if (held == KM_SHIFT && code == CODE_D) return HOTKEY_DESKTOP;
    if (held == KM_SHIFT && code == CODE_W) return HOTKEY_CLOSE_WINDOW;
    return HOTKEY_NONE;
}

static enum hotkey lookup(int code, unsigned mods, bool leader)
{
    unsigned held = mods & (KM_SHIFT | KM_CTRL | KM_ALT);
    bool ctrl_alt = (held & (KM_CTRL | KM_ALT)) == (KM_CTRL | KM_ALT);
    if (code == CODE_L && (leader || ctrl_alt)) return HOTKEY_LOCK;
    if (code == CODE_BACKSPACE && ctrl_alt) return HOTKEY_LOGOUT;
    if (code == CODE_F10 && held == 0 && !leader) return HOTKEY_MENU;
    if (code == CODE_SYSRQ && held == 0 && !leader) return HOTKEY_SHOT_BAR;
    if (leader ? held == KM_SHIFT : held == (KM_SHIFT | KM_CTRL | KM_ALT)) {
        if (code == CODE_3) return HOTKEY_SHOT_SCREEN;
        if (code == CODE_4) return HOTKEY_SHOT_AREA;
        if (code == CODE_5) return HOTKEY_SHOT_BAR;
    }
    /* The two openers want exactly their modifiers, so that apps keep every other combination. Leader+V
     * without Shift is not one of them: it is left for paste. */
    bool plain_ctrl_alt = !leader && held == (KM_CTRL | KM_ALT);
    if (code == CODE_SPACE && (plain_ctrl_alt || (leader && held == 0))) return HOTKEY_SEARCH;
    if (code == CODE_V && (plain_ctrl_alt || (leader && held == KM_SHIFT))) return HOTKEY_CLIPBOARD;
    if (code == CODE_TAB && (leader ? !(held & ~KM_SHIFT) : (held & ~KM_SHIFT) == (KM_CTRL | KM_ALT)))
        return held & KM_SHIFT ? HOTKEY_SWITCH_BACK : HOTKEY_SWITCH;
    return leader ? leader_shortcut(code, held) : HOTKEY_NONE;
}

enum hotkey hotkey_match(int code, unsigned mods, bool leader, bool shielded)
{
    enum hotkey k = lookup(code, mods, leader);
    return shielded && k != HOTKEY_NONE ? HOTKEY_IGNORED : k;
}
