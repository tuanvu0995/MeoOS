/* The table of what plays and its rules, without the kernel: gui/media.c locks it, tests/host/test_media.c runs
 * it on the build machine. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "media.h"

#define MEDIA_ENTRIES 4         /* processes that can have an entry at once */
#define MEDIA_QUEUE   8         /* commands that wait for one app; more are dropped */
#define MEDIA_RATE    20        /* publishes of one process in a second */

enum { MEDIA_OK = 0, MEDIA_BAD = -1, MEDIA_BUSY = -2 };

struct media_entry {
    bool     used;
    int      pid, uid;
    uint32_t serial;            /* of the task: tells a reused task number from the old one */
    struct media_info info;
    uint64_t started;           /* when it last began to play, as a count: the latest is shown */
    uint64_t second_ms;         /* the start of the second that `publishes` counts */
    int      publishes;
    uint8_t  queue[MEDIA_QUEUE];
    uint8_t  head, count;
};

struct media_table {
    struct media_entry entry[MEDIA_ENTRIES];
    uint64_t started;
    uint32_t version;           /* goes up when what is shown may have changed */
};

typedef bool (*media_alive_fn)(int pid, uint32_t serial);

/* What an app sent, made safe to show: ended texts cut between characters, control and broken bytes replaced. */
void media_core_sanitize(struct media_info *info);
/* Puts, changes or (MEDIA_NONE) removes the entry of a task. `info` is sanitized here. Returns the entry's index,
 * MEDIA_ENTRIES after a removal, or MEDIA_BAD / MEDIA_BUSY. */
int media_core_publish(struct media_table *t, int pid, uint32_t serial, int uid, struct media_info *info,
                       uint64_t now_ms, media_alive_fn alive);
/* Drops the entries of tasks that are gone and of users who are not signed in (uid -1: nobody). True if any went. */
bool media_core_reap(struct media_table *t, int signed_in_uid, media_alive_fn alive);
/* The entry that is shown to this user: of the live ones, the one that began to play last. -1: none. */
int media_core_current(const struct media_table *t, int uid, media_alive_fn alive);
/* Queues a button for an entry. False when the app does not take it now or its queue is full. */
bool media_core_command(struct media_table *t, int index, uint32_t button);
/* The next command of a task: the button, 0 when none waits, -1 when the task has no entry. */
int media_core_take(struct media_table *t, int pid, uint32_t serial);
