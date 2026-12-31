/* How programs share the GPU (docs/intel-render-design.md, "Sharing the GPU"): memory per program, whose turn it is
 * to submit, and a program that keeps hanging the engine. A program is named by a number the kernel gives (its user
 * and application). Plain bookkeeping: the caller supplies the time and serialises the calls. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TURNS_OWNERS        64          /* programs known at one time */
#define TURNS_WAITERS       32          /* submissions waiting for their turn */
#define TURNS_SLOTS         (TURNS_WAITERS + 1)     /* and one that only the composer's can take */
#define TURNS_FIRST_RUN     4           /* the composer's batches in a row while others wait; then one of theirs */
#define TURNS_HANGS         3           /* this many hung batches of one program ... */
#define TURNS_HANG_US       60000000ull /* ... within this long, and it is refused for this long */
#define TURNS_STALE_US      200000ull   /* a waiter that has not asked for this long is gone */

struct turns_owner {
    uint32_t key;
    bool used;
    uint64_t bytes;                     /* GPU memory it has made */
    uint64_t time;                      /* GPU time it has had, the measure of whose turn it is */
    uint32_t hangs;
    uint64_t hang_from, refused_until;
};

struct turns_waiter {
    bool used, running;
    bool first;                         /* the composer's */
    uint32_t key;
    uint64_t ticket, seen;
};

struct igd_turns {
    struct turns_owner owner[TURNS_OWNERS];
    struct turns_waiter waiter[TURNS_SLOTS];
    uint64_t tickets, floor;            /* 'floor': the time of the last one that was served */
    uint32_t passed;                    /* the composer's turns in a row that went before a waiting other */
};

/* False: the program would go over 'limit', or too many programs hold memory. */
bool turns_take(struct igd_turns *s, uint32_t key, uint64_t bytes, uint64_t limit);
void turns_give(struct igd_turns *s, uint32_t key, uint64_t bytes);

/* A place in the queue, or -1 when it is full. Then ask turns_start() until it answers true: among those waiting,
 * the program that has had the least GPU time goes first, and of two equals the one that came first. A program that
 * was away gets no credit for it. turns_end() gives the turn back.
 * With 'first' (the composer's submissions) it goes before all the others, at most TURNS_FIRST_RUN times in a row
 * while one of them waits. */
int  turns_join(struct igd_turns *s, uint32_t key, uint64_t now, bool first);
bool turns_start(struct igd_turns *s, int place, uint64_t now);
void turns_end(struct igd_turns *s, int place, uint64_t used_us);

void turns_hung(struct igd_turns *s, uint32_t key, uint64_t now);
bool turns_refused(const struct igd_turns *s, uint32_t key, uint64_t now);
