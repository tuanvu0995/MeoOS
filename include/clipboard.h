/* clipboard.h - the system clipboard: one item, kept on the system side so it outlives the app that
 * copied it and can be handed to another app whatever memory the two can see.
 *
 * Apps do not call this directly: they use win_clip_set / win_clip_get (include/win.h, the display server
 * checks that the caller owns the focused window) or, in Rust, sys::clipboard_set / clipboard_get.
 * The item has a type so that other kinds of data can be added; only UTF-8 text exists today.
 *
 * Secrets (a copied password): an item can carry a time to live and the identity of the app that put it.
 * When the time is up the system removes it by itself, whatever window has the focus and whether or not
 * that app still runs, and the app may remove its own item early without having the focus. Every buffer
 * that held clipboard data is overwritten with zeros before it is freed. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum clip_type { CLIP_NONE = 0, CLIP_TEXT = 1 };    /* CLIP_TEXT: UTF-8, no terminating NUL */
enum clip_flags { CLIP_SECRET = 1 };                /* the item is a secret: tools that list or keep clipboard content must skip it */

#define CLIP_MAX        (1024 * 1024)   /* largest item in bytes; a larger copy is refused, nothing is cut short */
#define CLIP_TTL_MAX_MS (10 * 60 * 1000u)   /* longest time to live that may be asked for */

int      clip_put(int type, const void *data, int len);    /* replaces the item; 0, or -1 (bad type, too large, bad UTF-8, no memory) */
/* The same with an owner (a non-zero number that identifies the app instance; 0 = nobody), a time to live
 * in milliseconds (0 = stays until replaced; more than CLIP_TTL_MAX_MS is refused) and CLIP_* flags. */
int      clip_put_owned(int type, const void *data, int len, uint64_t owner, uint32_t ttl_ms, unsigned flags);
int      clip_size(int type);                              /* bytes held of this type, 0 if none */
int      clip_read(int type, void *out, int max);          /* bytes copied (whole characters only for text) */
void     clip_clear(void);
/* Remove the item if `owner` put it as a secret and nothing has replaced it since. True if it was removed.
 * What anybody copied afterwards, the same app included, is never touched. */
bool     clip_clear_owned(uint64_t owner);
/* Remove the item if it is a secret, whoever put it. For the moments when the user leaves: screen lock,
 * log out (gui/session.c calls it at both; docs/ui/login-lock.md). */
void     clip_wipe_secret(void);
unsigned clip_flags(void);                                 /* CLIP_* flags of the item, 0 if none */
/* Remove the item if its time is up. Reads check this themselves, so an expired item is never handed out;
 * calling this regularly (the display server does, once a second) makes sure the bytes are also wiped from
 * memory on time when nobody reads. */
void     clip_expire(void);
uint32_t clip_serial(void);                                /* increases on every change */
