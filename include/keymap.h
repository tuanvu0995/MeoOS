/* keymap.h - US keyboard layout: Linux evdev key code + modifier state -> key and text.
 * Pure (no OS calls), so tools/test_keymap.c checks it on the host. Used by the display server. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum {                              /* state bits; the low four are WIN_MOD_SHIFT/CTRL/ALT/LEADER of win.h */
    KM_SHIFT = 1, KM_CTRL = 2, KM_ALT = 4,
    KM_LEADER = 8,                  /* the system's own modifier: the logo key, Cmd or Win on a keyboard */
    KM_CAPS = 0x10,                 /* Caps Lock is on: swaps the case of letters only */
    KM_NUM = 0x20,                  /* Num Lock is on: the numpad types digits, else it moves the caret */
};

/* Modifier that key code `code` is (KM_SHIFT, KM_CTRL, KM_ALT, KM_LEADER, left or right), or 0. */
unsigned keymap_modifier(int code);

/* The key code to act on when the user chose Alt as the Leader key (setting keyboard.leader_alt): the Alt and
 * logo keys change places, every other code stays. */
int keymap_swap_leader(int code);

/* The modifier bits a window is told for a key press. Leader with a printable key also counts as Ctrl, so
 * that every Ctrl shortcut of an app works with Leader too. `key` is what keymap_translate() gave. */
unsigned keymap_event_mods(unsigned mods, uint32_t key);

/* Translate a key press.
 *   *key  WK_* for editing/navigation/function keys; for a printable key the character of the key
 *         without Shift ('a', '1', '/'), so shortcuts read the same whatever Shift and Caps Lock are
 *   *ch   the text the key types (ASCII), or 0: no text for special keys or while Ctrl, Alt or Leader is held
 * Returns false for modifiers, lock keys and keys the layout does not have. */
bool keymap_translate(int code, unsigned state, uint32_t *key, uint32_t *ch);
