/* The system-wide shortcuts (include/hotkeys.h). */
#include "hotkeys.h"
#include "keymap.h"

enum {                                          /* Linux evdev key codes */
    CODE_1 = 2, CODE_3 = 4, CODE_4 = 5, CODE_5 = 6, CODE_9 = 10, CODE_BACKSPACE = 14, CODE_TAB = 15, CODE_W = 17,
    CODE_ENTER = 28, CODE_L = 38, CODE_V = 47, CODE_SPACE = 57, CODE_F10 = 68, CODE_KP_ENTER = 96, CODE_SYSRQ = 99,
};

/* The actions the user can give other keys, each with Leader, the modifiers named and a key. The Keyboard page
 * of System Settings has the same table (prefs/shortcut_rules.rs; its host test compares the two). */
struct binding { const char *name; enum hotkey k; uint8_t mods, code; };
#define NBINDINGS 16
static const struct binding defaults[NBINDINGS] = {
    { "search",      HOTKEY_SEARCH,      0,        57 },
    { "clipboard",   HOTKEY_CLIPBOARD,   KM_SHIFT, 47 },
    { "lock",        HOTKEY_LOCK,        0,        38 },
    { "close",       HOTKEY_CLOSE,       0,        17 },
    { "minimize",    HOTKEY_MINIMIZE,    0,        50 },
    { "half_left",   HOTKEY_HALF_LEFT,   KM_CTRL,  105 },
    { "half_right",  HOTKEY_HALF_RIGHT,  KM_CTRL,  106 },
    { "maximize",    HOTKEY_MAXIMIZE,    KM_CTRL,  103 },
    { "restore",     HOTKEY_RESTORE,     KM_CTRL,  108 },
    { "desktop",     HOTKEY_DESKTOP,     KM_SHIFT, 32 },
    { "terminal",    HOTKEY_TERMINAL,    0,        28 },
    { "quit",        HOTKEY_QUIT,        0,        16 },
    { "new_window",  HOTKEY_NEW_WINDOW,  0,        49 },
    { "shot_screen", HOTKEY_SHOT_SCREEN, KM_SHIFT, 4 },
    { "shot_area",   HOTKEY_SHOT_AREA,   KM_SHIFT, 5 },
    { "shot_bar",    HOTKEY_SHOT_BAR,    KM_SHIFT, 6 },
};
static struct { uint8_t mods, code; } user[NBINDINGS];
static bool changed[NBINDINGS];

static int number(const char **p)
{
    int n = -1;
    for (; **p >= '0' && **p <= '9'; (*p)++)
        if (n < 1000) n = (n < 0 ? 0 : n * 10) + (**p - '0');
    return n;
}

void hotkey_config(const char *text)
{
    for (int i = 0; i < NBINDINGS; i++) changed[i] = false;
    while (text && *text) {
        const char *name = text;
        while (*text && *text != '=' && *text != ';') text++;
        int len = (int)(text - name), mods = -1, code = -1;
        if (*text == '=') { text++; mods = number(&text); }
        if (*text == ':') { text++; code = number(&text); }
        bool whole = !*text || *text == ';';
        while (*text && *text != ';') text++;
        if (*text) text++;
        if (!whole || mods < 0 || mods > (KM_SHIFT | KM_CTRL | KM_ALT) || code < 0 || code > 255) continue;
        for (int i = 0; i < NBINDINGS; i++) {
            const char *n = defaults[i].name;
            int j = 0;
            while (j < len && n[j] && n[j] == name[j]) j++;
            if (j == len && !n[j]) { user[i].mods = (uint8_t)mods; user[i].code = (uint8_t)code; changed[i] = true; }
        }
    }
}

static unsigned mods_of(int i) { return changed[i] ? user[i].mods : defaults[i].mods; }
static int code_of(int i) { return changed[i] ? user[i].code : defaults[i].code; }

/* The shortcuts no setting moves. */
static enum hotkey fixed(int code, unsigned held, bool leader)
{
    bool ctrl_alt = (held & (KM_CTRL | KM_ALT)) == (KM_CTRL | KM_ALT);
    if (code == CODE_L && ctrl_alt) return HOTKEY_LOCK;
    if (code == CODE_BACKSPACE && ctrl_alt) return HOTKEY_LOGOUT;
    if (code == CODE_F10 && held == 0 && !leader) return HOTKEY_MENU;
    if (code == CODE_SYSRQ && held == 0 && !leader) return HOTKEY_SHOT_BAR;
    if (!leader && held == (KM_SHIFT | KM_CTRL | KM_ALT)) {
        if (code == CODE_3) return HOTKEY_SHOT_SCREEN;
        if (code == CODE_4) return HOTKEY_SHOT_AREA;
        if (code == CODE_5) return HOTKEY_SHOT_BAR;
    }
    if (!leader && held == (KM_CTRL | KM_ALT)) {
        if (code == CODE_SPACE) return HOTKEY_SEARCH;
        if (code == CODE_V) return HOTKEY_CLIPBOARD;
    }
    if (code == CODE_TAB && (leader ? !(held & ~KM_SHIFT) : (held & ~KM_SHIFT) == (KM_CTRL | KM_ALT)))
        return held & KM_SHIFT ? HOTKEY_SWITCH_BACK : HOTKEY_SWITCH;
    if (leader && held == 0 && code >= CODE_1 && code <= CODE_9) return (enum hotkey)(HOTKEY_DOCK_1 + (code - CODE_1));
    if (leader && held == KM_SHIFT && code == CODE_W) return HOTKEY_CLOSE_WINDOW;
    return HOTKEY_NONE;
}

static enum hotkey lookup(int code, unsigned mods, bool leader)
{
    /* Each shortcut wants exactly its modifiers, so that apps keep every other combination. */
    unsigned held = mods & (KM_SHIFT | KM_CTRL | KM_ALT);
    enum hotkey k = fixed(code, held, leader);
    if (k != HOTKEY_NONE || !leader) return k;
    if (code == CODE_KP_ENTER) code = CODE_ENTER;
    for (int i = 0; i < NBINDINGS; i++)
        if (code_of(i) == code && code && mods_of(i) == held) return defaults[i].k;
    return HOTKEY_NONE;
}

enum hotkey hotkey_match(int code, unsigned mods, bool leader, bool shielded)
{
    enum hotkey k = lookup(code, mods, leader);
    return shielded && k != HOTKEY_NONE ? HOTKEY_IGNORED : k;
}

static const char *key_name(int code, char one[2])
{
    static const struct { uint8_t code; const char *name; } named[] = {
        { 1, "Esc" }, { 14, "Backspace" }, { 15, "Tab" }, { 28, "Enter" }, { 57, "Space" }, { 59, "F1" }, { 60, "F2" },
        { 61, "F3" }, { 62, "F4" }, { 63, "F5" }, { 64, "F6" }, { 65, "F7" }, { 66, "F8" }, { 67, "F9" }, { 68, "F10" },
        { 87, "F11" }, { 88, "F12" }, { 102, "Home" }, { 103, "Up" }, { 104, "PgUp" }, { 105, "Left" }, { 106, "Right" },
        { 107, "End" }, { 108, "Down" }, { 109, "PgDn" }, { 110, "Ins" }, { 111, "Del" },
    };
    for (unsigned i = 0; i < sizeof(named) / sizeof(named[0]); i++)
        if (named[i].code == code) return named[i].name;
    uint32_t key, ch;
    if (!keymap_translate(code, 0, &key, &ch) || key <= ' ' || key > '~') return "";
    one[0] = (char)(key >= 'a' && key <= 'z' ? key - 'a' + 'A' : key);
    one[1] = 0;
    return one;
}

void hotkey_label(enum hotkey k, char *out, int cap)
{
    if (cap <= 0) return;
    out[0] = 0;
    for (int i = 0; i < NBINDINGS; i++) {
        if (defaults[i].k != k) continue;
        char one[2];
        const char *key = key_name(code_of(i), one);
        unsigned m = mods_of(i);
        const char *parts[] = { "Leader+", m & KM_CTRL ? "Ctrl+" : "", m & KM_ALT ? "Alt+" : "", m & KM_SHIFT ? "Shift+" : "", key };
        int n = 0;
        for (int p = 0; *key && p < 5; p++)
            for (const char *c = parts[p]; *c; c++) {
                if (n + 1 >= cap) { out[0] = 0; return; }
                out[n++] = *c;
            }
        out[n] = 0;
    }
}
