/* Host test for the US keymap (drivers/keymap.c). Run by tools/test-input.sh. */
#include <stdio.h>
#include "keymap.h"
#include "win.h"

static int fails, checks;

static void expect(int code, unsigned state, int ok, uint32_t key, uint32_t ch, const char *what)
{
    uint32_t k = 0, c = 0;
    int r = keymap_translate(code, state, &k, &c);
    checks++;
    if (r != ok || (ok && (k != key || c != ch))) {
        printf("FAIL %s: code %d state %#x -> ok=%d key=%#x ch=%#x, want ok=%d key=%#x ch=%#x\n", what, code, state, r, k, c, ok, key, ch);
        fails++;
    }
}

int main(void)
{
    /* every printable key of the main block: evdev code, plain, shifted */
    static const struct { int code; char plain, shift; } K[] = {
        { 41, '`', '~' }, { 2, '1', '!' }, { 3, '2', '@' }, { 4, '3', '#' }, { 5, '4', '$' }, { 6, '5', '%' }, { 7, '6', '^' },
        { 8, '7', '&' }, { 9, '8', '*' }, { 10, '9', '(' }, { 11, '0', ')' }, { 12, '-', '_' }, { 13, '=', '+' },
        { 16, 'q', 'Q' }, { 17, 'w', 'W' }, { 18, 'e', 'E' }, { 19, 'r', 'R' }, { 20, 't', 'T' }, { 21, 'y', 'Y' }, { 22, 'u', 'U' },
        { 23, 'i', 'I' }, { 24, 'o', 'O' }, { 25, 'p', 'P' }, { 26, '[', '{' }, { 27, ']', '}' }, { 43, '\\', '|' },
        { 30, 'a', 'A' }, { 31, 's', 'S' }, { 32, 'd', 'D' }, { 33, 'f', 'F' }, { 34, 'g', 'G' }, { 35, 'h', 'H' }, { 36, 'j', 'J' },
        { 37, 'k', 'K' }, { 38, 'l', 'L' }, { 39, ';', ':' }, { 40, '\'', '"' },
        { 44, 'z', 'Z' }, { 45, 'x', 'X' }, { 46, 'c', 'C' }, { 47, 'v', 'V' }, { 48, 'b', 'B' }, { 49, 'n', 'N' }, { 50, 'm', 'M' },
        { 51, ',', '<' }, { 52, '.', '>' }, { 53, '/', '?' }, { 57, ' ', ' ' }, { 86, '\\', '|' },
    };
    for (unsigned i = 0; i < sizeof(K) / sizeof(K[0]); i++) {
        int letter = K[i].plain >= 'a' && K[i].plain <= 'z';
        uint32_t p = (uint8_t)K[i].plain, s = (uint8_t)K[i].shift;
        expect(K[i].code, 0, 1, p, p, "plain");
        expect(K[i].code, KM_SHIFT, 1, p, s, "shift");
        expect(K[i].code, KM_CAPS, 1, p, letter ? s : p, "caps lock changes letters only");
        expect(K[i].code, KM_CAPS | KM_SHIFT, 1, p, letter ? p : s, "caps lock + shift");
        expect(K[i].code, KM_CTRL, 1, p, 0, "ctrl: a key, no text");
        expect(K[i].code, KM_CTRL | KM_SHIFT, 1, p, 0, "ctrl+shift: the same key");
        expect(K[i].code, KM_ALT, 1, p, 0, "alt: a key, no text");
    }
    /* editing and navigation keys */
    static const struct { int code; uint32_t key; } S[] = {
        { 1, WK_ESC }, { 14, WK_BACKSPACE }, { 15, WK_TAB }, { 28, WK_ENTER }, { 96, WK_ENTER }, { 111, WK_DELETE }, { 110, WK_INSERT },
        { 105, WK_LEFT }, { 106, WK_RIGHT }, { 103, WK_UP }, { 108, WK_DOWN }, { 102, WK_HOME }, { 107, WK_END },
        { 104, WK_PGUP }, { 109, WK_PGDN }, { 59, WK_F1 }, { 68, WK_F1 + 9 }, { 87, WK_F1 + 10 }, { 88, WK_F1 + 11 },
    };
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        expect(S[i].code, 0, 1, S[i].key, 0, "special");
        expect(S[i].code, KM_SHIFT | KM_CTRL | KM_CAPS, 1, S[i].key, 0, "special with modifiers");
    }
    /* numpad: digits with Num Lock, navigation without; operators always */
    static const struct { int code; char num; uint32_t nav; } N[] = {
        { 71, '7', WK_HOME }, { 72, '8', WK_UP }, { 73, '9', WK_PGUP }, { 75, '4', WK_LEFT }, { 77, '6', WK_RIGHT },
        { 79, '1', WK_END }, { 80, '2', WK_DOWN }, { 81, '3', WK_PGDN }, { 82, '0', WK_INSERT }, { 83, '.', WK_DELETE },
    };
    for (unsigned i = 0; i < sizeof(N) / sizeof(N[0]); i++) {
        expect(N[i].code, KM_NUM, 1, (uint8_t)N[i].num, (uint8_t)N[i].num, "numpad with num lock");
        expect(N[i].code, KM_NUM | KM_SHIFT | KM_CAPS, 1, (uint8_t)N[i].num, (uint8_t)N[i].num, "numpad ignores shift and caps");
        expect(N[i].code, 0, 1, N[i].nav, 0, "numpad without num lock");
    }
    expect(76, KM_NUM, 1, '5', '5', "numpad 5");
    expect(76, 0, 0, 0, 0, "numpad 5 without num lock does nothing");
    expect(98, 0, 1, '/', '/', "numpad /");   expect(55, 0, 1, '*', '*', "numpad *");
    expect(74, 0, 1, '-', '-', "numpad -");   expect(78, KM_NUM, 1, '+', '+', "numpad +");
    /* modifiers and lock keys are not keys of their own */
    static const int M[] = { 42, 54, 29, 97, 56, 100, 58, 69, 125, 0, 200 };
    for (unsigned i = 0; i < sizeof(M) / sizeof(M[0]); i++) expect(M[i], 0, 0, 0, 0, "modifier / unknown");
    checks += 6;
    expect(46, KM_LEADER, 1, 'c', 0, "leader: a key, no text");
    if (keymap_swap_leader(56) != 125 || keymap_swap_leader(100) != 126 || keymap_swap_leader(125) != 56 ||
        keymap_swap_leader(126) != 100 || keymap_swap_leader(30) != 30) {
        printf("FAIL keymap_swap_leader\n"); fails++;
    }
    /* Leader counts as Ctrl with a printable key only */
    if (keymap_event_mods(KM_LEADER, 'c') != (KM_LEADER | KM_CTRL) || keymap_event_mods(KM_LEADER, 0x105) != KM_LEADER ||
        keymap_event_mods(KM_SHIFT, 'c') != KM_SHIFT) {
        printf("FAIL keymap_event_mods\n"); fails++;
    }
    if (keymap_modifier(42) != KM_SHIFT || keymap_modifier(54) != KM_SHIFT || keymap_modifier(29) != KM_CTRL ||
        keymap_modifier(97) != KM_CTRL || keymap_modifier(56) != KM_ALT || keymap_modifier(100) != KM_ALT || keymap_modifier(30) != 0 ||
        keymap_modifier(125) != KM_LEADER || keymap_modifier(126) != KM_LEADER) {
        printf("FAIL keymap_modifier\n"); fails++;
    }
    printf("keymap: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
