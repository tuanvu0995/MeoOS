/* SSH library: failed logins per source address, for any listener. See include/ssh.h.
 *
 * A small table of addresses that failed recently. From the LOCK_FREE-th failure on, the address is
 * refused for LOCK_BASE seconds, twice as long after every further failure, up to LOCK_CAP. An
 * entry is forgotten LOCK_FORGET seconds after its last failure or the end of its lock, or at a
 * successful login. The table lives in RAM: a restart clears it.
 *
 * When all slots are taken, a new address replaces the entry that is not locked and failed longest
 * ago, or, if every entry is locked, the one whose lock ends first. An attacker with more addresses
 * than slots can therefore push entries out. */
#include "kernel.h"
#include "ssh.h"

#define LOCK_FREE   5
#define LOCK_BASE   30
#define LOCK_CAP    3600
#define LOCK_FORGET 900

#define ENTRY(l, i) (&(l)->e[i])

static int lock_find(struct ssh_lockout *l, uint32_t addr, uint32_t now)
{
    int hit = -1;
    for (int i = 0; i < SSH_LOCK_SLOTS; i++) {
        uint32_t end = ENTRY(l, i)->until > ENTRY(l, i)->last ? ENTRY(l, i)->until : ENTRY(l, i)->last;
        if (ENTRY(l, i)->fails && now > end + LOCK_FORGET) ENTRY(l, i)->fails = 0;      /* expired */
        if (ENTRY(l, i)->fails && ENTRY(l, i)->addr == addr) hit = i;
    }
    return hit;
}

uint32_t ssh_lockout_remaining(struct ssh_lockout *l, uint32_t addr, uint32_t now, bool *first)
{
    uint32_t left = 0;
    int i = lock_find(l, addr, now);
    if (first) *first = false;
    if (i >= 0 && ENTRY(l, i)->until > now) {
        left = ENTRY(l, i)->until - now;
        if (first) *first = !ENTRY(l, i)->reported;
        ENTRY(l, i)->reported = true;
    }
    return left;
}

uint32_t ssh_lockout_fail(struct ssh_lockout *l, uint32_t addr, uint32_t now)
{
    uint32_t locked = 0;
    int i = lock_find(l, addr, now);
    if (i < 0) {
        i = 0;
        for (int c = 0; c < SSH_LOCK_SLOTS && ENTRY(l, i)->fails; c++) {
            bool c_locked = ENTRY(l, c)->until > now, v_locked = ENTRY(l, i)->until > now;
            if (!ENTRY(l, c)->fails) i = c;
            else if (c_locked != v_locked) { if (!c_locked) i = c; }
            else if (c_locked ? ENTRY(l, c)->until < ENTRY(l, i)->until : ENTRY(l, c)->last < ENTRY(l, i)->last) i = c;
        }
        memset(ENTRY(l, i), 0, sizeof(*ENTRY(l, i)));
        ENTRY(l, i)->addr = addr;
    }
    if (ENTRY(l, i)->fails < 255) ENTRY(l, i)->fails++;
    ENTRY(l, i)->last = now;
    if (ENTRY(l, i)->fails >= LOCK_FREE) {
        uint32_t steps = (uint32_t)(ENTRY(l, i)->fails - LOCK_FREE);
        locked = steps >= 7 ? LOCK_CAP : (uint32_t)LOCK_BASE << steps;
        if (locked > LOCK_CAP) locked = LOCK_CAP;
        ENTRY(l, i)->until = now + locked;
        ENTRY(l, i)->reported = false;
    }
    return locked;
}

void ssh_lockout_clear(struct ssh_lockout *l, uint32_t addr, uint32_t now)
{
    int i = lock_find(l, addr, now);
    if (i >= 0) ENTRY(l, i)->fails = 0;
}
