/* The event queue of one window: see include/evqueue.h for the policy. */
#include "evqueue.h"

static bool mergeable(const struct win_event *e)
{
    return e->type == WIN_EV_MOUSE_MOVE || e->type == WIN_EV_SCROLL || e->type == WIN_EV_RAW_MOTION;
}

/* Equal in everything but the coordinates? The whole mods byte counts, flags in its high bits included. */
static bool same_kind(const struct win_event *a, const struct win_event *b)
{
    return a->type == b->type && a->button == b->button && a->mods == b->mods && a->down == b->down
        && a->key == b->key && a->ch == b->ch;
}

static void merge(struct win_event *into, const struct win_event *ev)
{
    if (ev->type != WIN_EV_MOUSE_MOVE) { into->x += ev->x; into->y += ev->y; }  /* steps and raw motion add up */
    else { into->x = ev->x; into->y = ev->y; }                                  /* the newest position wins */
    into->time_us = ev->time_us;
}

static struct win_event *at(struct evq *q, uint32_t i) { return &q->q[i % EVQ_SIZE]; }

bool evq_waiting(const struct evq *q, uint8_t type)
{
    for (uint32_t i = q->tail; i != q->head; i++) if (q->q[i % EVQ_SIZE].type == type) return true;
    return false;
}

enum evq_result evq_push(struct evq *q, const struct win_event *ev)
{
    uint32_t n = evq_count(q);
    if (ev->type == WIN_EV_THEME || ev->type == WIN_EV_WINDOWS || ev->type == WIN_EV_SCALE) {    /* a state, not a step: the waiting one is brought up to date */
        for (uint32_t i = q->tail; i != q->head; i++) {
            if (at(q, i)->type != ev->type) continue;
            *at(q, i) = *ev;
            q->merged++;
            return EVQ_MERGED;
        }
    }
    if (ev->type == WIN_EV_DRAG) {          /* where the drag is now: the waiting one is brought up to date, unless it
                                               belongs to an earlier visit (a leave or a drop came after it) */
        for (uint32_t i = q->head; i != q->tail; i--) {
            uint8_t t = at(q, i - 1)->type;
            if (t == WIN_EV_DRAG_LEAVE || t == WIN_EV_DROP) break;
            if (t != WIN_EV_DRAG) continue;
            *at(q, i - 1) = *ev;
            q->merged++;
            return EVQ_MERGED;
        }
        if (n >= EVQ_SIZE - EVQ_RESERVE) { q->dropped_moves++; return EVQ_DROPPED_MOVE; }  /* the next one tries again */
    }
    if (mergeable(ev)) {
        if (n && same_kind(at(q, q->head - 1), ev)) { merge(at(q, q->head - 1), ev); q->merged++; return EVQ_MERGED; }
        if (n >= EVQ_SIZE - EVQ_RESERVE) {
            /* No room for moves. Put the position into the newest waiting event of the same kind, so the
             * app still ends up with the latest one; buttons carry their own position, so order is safe. */
            for (uint32_t i = q->head; i != q->tail; i--)
                if (same_kind(at(q, i - 1), ev)) { merge(at(q, i - 1), ev); q->merged++; return EVQ_MERGED; }
            q->dropped_moves++;
            return EVQ_DROPPED_MOVE;
        }
    } else if (n >= EVQ_SIZE) {
        uint32_t i = q->tail;
        while (i != q->head && !mergeable(at(q, i))) i++;
        if (i == q->head) { q->lost++; return EVQ_LOST; }
        for (; i + 1 != q->head; i++) *at(q, i) = *at(q, i + 1);                /* close the gap, order kept */
        q->head--;
        *at(q, q->head++) = *ev;
        q->evicted_moves++;
        return EVQ_EVICTED_MOVE;
    }
    *at(q, q->head++) = *ev;
    if (n + 1 > q->max_depth) q->max_depth = n + 1;
    return EVQ_ADDED;
}

bool evq_pop(struct evq *q, struct win_event *out)
{
    if (evq_empty(q)) return false;
    struct win_event *slot = at(q, q->tail++);
    *out = *slot;
    *slot = (struct win_event){ 0 };        /* what was typed does not stay behind in the queue */
    return true;
}

void evq_wipe(struct evq *q)
{
    volatile unsigned char *p = (volatile unsigned char *)q->q;
    for (unsigned i = 0; i < sizeof(q->q); i++) p[i] = 0;
    q->tail = q->head;
}
