/* instances.h - what the display server remembers to keep one instance of an app (docs/apps/apps.md, "One instance").
 *
 * An entry stands for an instance of a single-instance app that is starting (launched, no window yet) or has files
 * waiting to be opened. A running instance with a window and nothing waiting needs no entry: its windows say who
 * it is. Fixed size, nothing allocated. Pure logic: gui/instances.c builds on the host for
 * tools/test_instances.c. The caller does the locking. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define INST_SLOTS      8           /* instances remembered at the same time */
#define INST_OPENS      4           /* files that can wait for one instance */
#define INST_ARG_MAX    2112        /* bytes of one waiting argument and its directory, both NULs included: a quoted
                                     * path and a directory of full length (gui/compositor.c checks it) */
#define INST_TEXT_MAX   (INST_ARG_MAX + 1024)   /* bytes of all that waits for one instance */
#define INST_APP_MAX    32          /* bytes of an app id, NUL included */
#define INST_START_MS   60000       /* an instance without a window after this long is forgotten */

struct inst {
    bool     used, windowed;
    char     app[INST_APP_MAX];
    int      uid;
    int      pid;                   /* 0 until inst_bind(): the program is being started */
    uint32_t serial, since_ms;
    int      count, used_bytes;     /* what waits, oldest first: argument, NUL, directory, NUL, the next ... */
    char     open[INST_TEXT_MAX];
};

struct inst_table { struct inst e[INST_SLOTS]; };

typedef bool (*inst_alive_fn)(int pid, uint32_t serial);

/* Told about an entry that is forgotten with arguments still waiting, before it is wiped */
typedef void (*inst_lost_fn)(const struct inst *e);

/* Forget instances that ended, that opened no window in INST_START_MS, or that have a window and nothing waiting.
 * What waited for a forgotten instance goes with it. */
void inst_expire(struct inst_table *t, uint32_t now_ms, inst_alive_fn alive, inst_lost_fn lost);
struct inst *inst_add(struct inst_table *t, const char *app, int uid, uint32_t now_ms);      /* NULL: table full */
void inst_bind(struct inst *e, int pid, uint32_t serial);
void inst_drop(struct inst *e);
struct inst *inst_starting(struct inst_table *t, const char *app, int uid);     /* one that has no window yet */
struct inst *inst_by_task(struct inst_table *t, int pid, uint32_t serial);
/* Queue a launch line's argument, with the directory a relative path in it starts from ("" none).
 * 0; -1 full or too long (nothing is cut or replaced). */
int  inst_queue(struct inst *e, const char *arg, const char *dir);
const char *inst_oldest(const struct inst *e);          /* the oldest waiting argument, "" when none */
/* The oldest waiting argument, then its directory, each NUL terminated: the length of the argument, 0 when none
 * waits, -1 when out is too small (it stays). */
int  inst_take(struct inst *e, char *out, size_t max);
/* The first word of a launch line without its quotes (single quotes and \, as meokit's quote_arg writes them):
 * its length, or -1 when it does not fit. */
int  inst_first_word(const char *line, char *out, size_t max);
