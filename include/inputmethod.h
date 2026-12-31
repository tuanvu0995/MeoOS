/* inputmethod.h - the input-method stage of the text input path.
 *
 *   key code --keymap--> key + text --[ input method ]--> events for the focused window
 *
 * The display server passes every key press through the active input method while the focused window
 * has a normal text field focused (win_text_input(id, WIN_TEXT_NORMAL); the c3ui widgets declare this by
 * themselves). A method either leaves the key alone, or consumes it and says what to type instead:
 * "delete N characters before the caret, then insert this text". That is enough for composing methods
 * (Vietnamese Telex, dead keys, ...) without any support in the apps. Password fields and windows
 * without a text field (terminals, games) are never filtered.
 *
 * Only the pass-through English method exists today. To add one: fill a struct input_method and call
 * im_register() at start-up. The active method is the setting "input.method" (its id, default "en");
 * im_select() writes it, im_current() reads it, e.g. im_current()->label ("EN") for a status block. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define IM_TEXT_MAX 16

struct im_key {                     /* one key press, after the keymap */
    uint32_t key;                   /* WK_* or the unshifted ASCII character of the key */
    uint32_t ch;                    /* the text it would type, 0 if none */
    uint8_t mods;                   /* WIN_MOD_* */
};

struct im_result {                  /* filled by a method that consumed the key (zeroed before the call) */
    uint8_t backspaces;             /* delete this many characters before the caret ... */
    uint8_t count;                  /* ... then insert text[0..count) (Unicode code points) */
    uint32_t text[IM_TEXT_MAX];
};

struct input_method {
    const char *id;                 /* value of the "input.method" setting: "en" */
    const char *label;              /* two or three letters for a status block: "EN" */
    const char *name;               /* for a settings list: "English (US)" */
    void (*reset)(void);            /* forget any word in progress (caret moved, focus changed); may be NULL */
    bool (*key)(const struct im_key *in, struct im_result *out);    /* true = consumed; NULL = pass everything through */
};

int  im_register(const struct input_method *m);     /* 0, or -1 if the table is full */
int  im_count(void);
const struct input_method *im_get(int index);       /* NULL past the end; index 0 is English */
const struct input_method *im_current(void);        /* never NULL */
int  im_select(const char *id);                     /* 0, or -1 if there is no such method; saved in the settings */

/* For the display server: */
void im_reset(void);
bool im_filter(const struct im_key *in, struct im_result *out);
