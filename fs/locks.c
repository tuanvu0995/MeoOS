/* Advisory file locks (include/flocks.h). One table, under one mutex that no wait holds: who has to wait sleeps
 * on the table's key (poll.h) and looks again whenever a lock is given back. */
#include "kernel.h"
#include "ksync.h"
#include "poll.h"
#include "flocks.h"
#include "signal.h"

enum { E_AGAIN = 11, E_INTR = 4, E_DEADLK = 35, E_NOLCK = 37 };

struct held { bool used; struct lock_req r; };
static struct held table[LOCK_TABLE];
static struct rmutex mutex = RMUTEX_INIT;

/* Record lock owners that sleep in lock_set(), and whom each waits for: for finding a ring */
#define WAITERS 64
static struct waits { uint64_t who, on; } waiting[WAITERS];

static void enter(void) { task_nokill_enter(); rmutex_lock(&mutex); }
static void leave(void) { rmutex_unlock(&mutex); task_nokill_leave(); }

static bool overlap(const struct lock_req *a, const struct lock_req *b)
{
    return a->start <= b->end && b->start <= a->end;
}

/* The lock of another owner that r cannot live with, or NULL */
static const struct lock_req *in_the_way(const struct lock_req *r)
{
    for (int i = 0; i < LOCK_TABLE; i++) {
        const struct lock_req *h = &table[i].r;
        if (table[i].used && h->node == r->node && h->kind == r->kind && h->owner != r->owner && overlap(h, r) &&
            (h->type == LOCK_EXCLUSIVE || r->type == LOCK_EXCLUSIVE))
            return h;
    }
    return NULL;
}

static struct held *free_entry(void)
{
    for (int i = 0; i < LOCK_TABLE; i++) if (!table[i].used) return &table[i];
    return NULL;
}

/* Replace what the owner has in the range of r by r (LOCK_NONE: by nothing). A lock that reaches past the range
 * keeps the rest: cut in two, it needs one entry more. -ENOLCK leaves the table as it was. */
static int place(const struct lock_req *r)
{
    int need = r->type != LOCK_NONE, have = 0;
    for (int i = 0; i < LOCK_TABLE; i++) {
        const struct lock_req *h = &table[i].r;
        if (!table[i].used) { have++; continue; }
        if (h->node != r->node || h->kind != r->kind || h->owner != r->owner || !overlap(h, r)) continue;
        if (h->start < r->start && h->end > r->end) need++;                 /* cut in two */
        else if (h->start >= r->start && h->end <= r->end) have++;          /* goes */
    }
    if (need > have) return -E_NOLCK;
    for (int i = 0; i < LOCK_TABLE; i++) {
        struct lock_req *h = &table[i].r;
        if (!table[i].used || h->node != r->node || h->kind != r->kind || h->owner != r->owner || !overlap(h, r)) continue;
        if (h->start < r->start && h->end > r->end) {
            struct held *rest = free_entry();
            *rest = (struct held){ true, *h };
            rest->r.start = r->end + 1;
            h->end = r->start - 1;
        } else if (h->start < r->start) h->end = r->start - 1;
        else if (h->end > r->end) h->start = r->end + 1;
        else table[i].used = false;
    }
    if (r->type != LOCK_NONE) *free_entry() = (struct held){ true, *r };
    return 0;
}

/* A flock() that has to wait gives up what the open file holds first, as on Linux: two holders of a shared lock
 * that both ask for the exclusive one would otherwise wait for each other for good. True if it held one. */
static bool give_up(const struct lock_req *r)
{
    bool any = false;
    for (int i = 0; i < LOCK_TABLE; i++)
        if (table[i].used && table[i].r.node == r->node && table[i].r.kind == r->kind && table[i].r.owner == r->owner) {
            table[i].used = false;
            any = true;
        }
    return any;
}

/* Does `on` wait, through any number of others, for `who`? Mutex held. */
static bool ring(uint64_t who, uint64_t on)
{
    for (int step = 0; step < WAITERS; step++) {
        if (on == who) return true;
        int i = 0;
        while (i < WAITERS && waiting[i].who != on) i++;
        if (i == WAITERS) return false;
        on = waiting[i].on;
    }
    return true;
}

static void note_wait(uint64_t who, uint64_t on)
{
    struct waits *free = NULL;
    for (int i = 0; i < WAITERS; i++) {
        if (waiting[i].who == who) { waiting[i].on = on; return; }
        if (!waiting[i].who && !free) free = &waiting[i];
    }
    if (free) *free = (struct waits){ who, on };
}

static void forget_wait(uint64_t who)
{
    for (int i = 0; i < WAITERS; i++) if (waiting[i].who == who) waiting[i] = (struct waits){ 0, 0 };
}

int lock_set(const struct lock_req *r, bool wait)
{
    int result;
    poll_begin();
    for (;;) {
        poll_watch(table);
        enter();
        const struct lock_req *other = r->type == LOCK_NONE ? NULL : in_the_way(r);
        bool gave_up = false;
        if (!other) result = place(r);
        else if (!wait) result = -E_AGAIN;
        else if (r->kind == LOCK_RECORD && ring(r->owner, other->owner)) result = -E_DEADLK;
        else {
            result = 1;                             /* sleep and look again */
            if (r->kind == LOCK_RECORD) note_wait(r->owner, other->owner);
            else gave_up = give_up(r);
        }
        if (result != 1) forget_wait(r->owner);
        leave();
        if (gave_up) poll_notify(table);
        if (result != 1) break;
        if (task_kill_pending() || signal_pending()) {
            enter();
            forget_wait(r->owner);
            leave();
            result = -E_INTR;
            break;
        }
        poll_sleep(0);
    }
    poll_end();
    if (!result) poll_notify(table);                /* a lock may have been given back or made weaker */
    return result;
}

void lock_test(struct lock_req *r)
{
    enter();
    const struct lock_req *other = in_the_way(r);
    if (other) *r = *other;
    else r->type = LOCK_NONE;
    leave();
}

void lock_drop(int kind, uint64_t owner, uint32_t node)
{
    bool any = false;
    enter();
    for (int i = 0; i < LOCK_TABLE; i++)
        if (table[i].used && table[i].r.kind == kind && table[i].r.owner == owner && (!node || table[i].r.node == node)) {
            table[i].used = false;
            any = true;
        }
    if (!node) forget_wait(owner);
    leave();
    if (any) poll_notify(table);
}
