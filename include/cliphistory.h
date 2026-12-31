/* cliphistory.h - the clipboard history: a short, bounded list of what the signed-in user copied.
 *
 * Only the display server uses it. There is no system call, so no app can read or change it: an app only
 * ever receives the one item the user pastes, through the clipboard (include/clipboard.h).
 *
 * The history lives in memory only. Secrets (CLIP_SECRET) are never recorded. The caller must empty it
 * with cliph_clear() at sign-out; every buffer is overwritten with zeros before it is freed.
 *
 * No locking here: the caller holds the display server lock around every call, and keeps holding it
 * while it uses the `data` pointer of a struct cliph_item. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CLIPH_MAX_ITEMS     25              /* entries, pinned ones included */
#define CLIPH_MAX_PINNED    10              /* so that new copies always have room */
#define CLIPH_MAX_ITEM      (256 * 1024)    /* bytes; a larger copy stays on the clipboard but is not kept */
#define CLIPH_MAX_BYTES     (1024 * 1024)   /* bytes of text held by all entries together */

struct cliph_item {
    uint32_t id;            /* stable while the entry exists, never 0; use it for actions, not the index */
    const uint8_t *data;    /* UTF-8, no terminating NUL */
    int len;
    bool pinned;
};

/* Record a copy of UTF-8 text. `flags` are the CLIP_* flags it was copied with. Text that is already in
 * the history moves to the top and keeps its pin. False if nothing was recorded: a secret, nothing but
 * white space, too large, no memory, or pinned entries leave no room. */
bool cliph_add(const void *data, int len, unsigned flags);
int  cliph_count(void);
/* The entry at `index` in display order: pinned first, then the rest, each newest first. */
bool cliph_get(int index, struct cliph_item *out);
bool cliph_find(uint32_t id, struct cliph_item *out);
bool cliph_set_pinned(uint32_t id, bool pinned);    /* false: unknown id, or CLIPH_MAX_PINNED reached */
bool cliph_remove(uint32_t id);
void cliph_clear(void);                             /* everything, pinned entries too */

/* One line that stands for `data` in the list: the first line with something on it, without leading
 * white space, control characters shown as spaces, ending in "..." if it was cut to fit `max` bytes
 * (terminator included, at least 4). Never splits a character. Returns the number of lines in the text. */
int  cliph_preview(const void *data, int len, char *out, size_t max);
