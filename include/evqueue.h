/* evqueue.h - the event queue of one window, and its overflow policy (docs/ui/text-input.md, "Queues").
 *
 * Fixed size, no allocation. What may be lost and what may not:
 *   - Pointer moves are merged: a move replaces the newest waiting move instead of being added, so a slow
 *     app sees the latest position and the queue cannot fill with moves. Scroll steps add up the same way.
 *     Two events merge only if everything but their coordinates is equal (type, button, mods, down, key,
 *     ch): the whole mods byte is compared, so events that differ in any flag carried there stay apart.
 *   - A theme change (WIN_EV_THEME) or a change of the window list (WIN_EV_WINDOWS) replaces one that still
 *     waits: there is never more than one of each.
 *   - The last EVQ_RESERVE slots are for other events only (keys, characters, buttons, focus, close ...).
 *   - If the queue is full of such events, the oldest waiting move or scroll gives up its place. Only when
 *     there is none left is the new event lost; that is counted in `lost` and reported by the owner.
 * Pure logic: gui/evqueue.c builds on the host for tools/test_evqueue.c. The caller does the locking. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "win.h"

#define EVQ_SIZE    256     /* events a window can have waiting */
#define EVQ_RESERVE 64      /* of these, slots that pointer moves and scroll steps may not take */

struct evq {
    struct win_event q[EVQ_SIZE];
    uint32_t head, tail;            /* next to write, next to read (free-running; index = value % EVQ_SIZE) */
    uint32_t merged, dropped_moves, evicted_moves, lost, max_depth;     /* counters since the queue was made */
};

enum evq_result {
    EVQ_ADDED,          /* appended */
    EVQ_MERGED,         /* a move or scroll joined one that was waiting */
    EVQ_DROPPED_MOVE,   /* a move or scroll with nowhere to go (its position is not lost: see evq_push) */
    EVQ_EVICTED_MOVE,   /* appended after the oldest waiting move or scroll made room */
    EVQ_LOST,           /* full of keys and buttons: the event is lost */
};

static inline uint32_t evq_count(const struct evq *q) { return q->head - q->tail; }
static inline bool evq_empty(const struct evq *q) { return q->head == q->tail; }
/* Does an event of this type wait in the queue? */
bool evq_waiting(const struct evq *q, uint8_t type);
enum evq_result evq_push(struct evq *q, const struct win_event *ev);
bool evq_pop(struct evq *q, struct win_event *out);    /* the slot that was read is cleared */
/* Empty the queue and overwrite every slot with zeros (for a window that closes: what was typed into it
 * must not stay in memory). The counters are kept. */
void evq_wipe(struct evq *q);
