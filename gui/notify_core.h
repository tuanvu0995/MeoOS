/* notify_core.h - the part of the notifications that needs no kernel: text and name rules, and the queue of
 * live entries (posts of notify_post_ex() that still wait for the user). Used by gui/notify.c only and tested
 * on the build machine by tests/host/notify_test.c.
 *
 * Nothing here locks. gui/notify.c calls the live_* functions with interrupts off, except live_prepare(). */
#pragma once
#include "notify.h"

struct live_entry {
    struct notify_item item;
    uint32_t id;                        /* never 0 */
    uint32_t seq;                       /* position in the history (set by the store), for the unread mark */
    uint32_t until_ms;                  /* when an entry without NOTIFY_F_STICKY ends; valid once seen */
    uint8_t  flags;                     /* NOTIFY_F_* */
    bool     seen;                      /* was on screen: its time runs */
    char     action[2][NOTIFY_LABEL_MAX];       /* "" = no button */
    char     open_args[NOTIFY_ARGS_MAX];        /* "" = a click starts nothing */
    void   (*on_action)(uint32_t id, int action, void *ctx);
    void    *ctx;
};

struct live_queue {
    struct live_entry e[NOTIFY_LIVE_MAX];       /* e[0 .. n-1], oldest first */
    int      n;
    uint32_t last_id;
};

/* Copy at most max-1 bytes, never half a UTF-8 character. Control characters and line breaks (C0, DEL, C1,
 * U+2028, U+2029) become spaces. n: length of src, which may also end earlier with a 0. */
void notify_copy_text(char *dst, int max, const char *src, int n);
bool notify_name_ok(const char *app);           /* 1 to NOTIFY_APP_MAX-1 of A-Z a-z 0-9 - _ . */
int  notify_kind_ok(int kind);                  /* the kind, or NOTIFY_INFO for an unknown value */

/* Check a request and copy it into an entry (without id and time): NOTIFY_OK or NOTIFY_INVAL. */
int  live_prepare(struct live_entry *out, const struct notify_req *r);
/* Append a copy of the entry. Returns its new id, or 0 when the queue is full. */
uint32_t live_add(struct live_queue *q, const struct live_entry *e);
/* Remove an entry and hand it over (out may be NULL). Of several callers with one id exactly one gets true. */
bool live_take(struct live_queue *q, uint32_t id, struct live_entry *out);
/* Copy the entries with NOTIFY_F_ALARM, the oldest first, at most max. Returns how many. */
int  live_alarms(const struct live_queue *q, struct notify_alarm *out, int max);
/* live_take() for a button press on an alarm: false, and the entry stays, unless it has NOTIFY_F_ALARM and the
 * button (0 or 1) exists. */
bool live_take_alarm(struct live_queue *q, uint32_t id, int button, struct live_entry *out);
/* Drop entries without NOTIFY_F_STICKY whose time is over, or that Do Not Disturb silences. True if any was. */
bool live_expire(struct live_queue *q, uint32_t now_ms, bool dnd);
/* Copy the entries that belong on screen now, the oldest first, and start their time. Returns how many. */
int  live_show(struct live_queue *q, uint32_t now_ms, bool dnd, struct live_entry out[NOTIFY_LIVE_VISIBLE]);
