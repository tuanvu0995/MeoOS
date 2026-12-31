/* The ring between input drivers and the display server: see inputring.h for the policy. */
#include "inputring.h"

enum { EV_SYN = 0, EV_KEY = 1, EV_REL = 2, EV_ABS = 3 };

static uint32_t count(const struct inring *r) { return r->head - r->tail; }

static void store(struct inring *r, uint16_t type, uint16_t code, uint32_t value, uint8_t kind, uint64_t us)
{
    r->ev[r->head++ % INRING_SIZE] = (struct vinput_event){ .type = type, .code = code, .value = value, .kind = kind, .us = us };
    r->stored++;
    if (count(r) > r->max_depth) r->max_depth = count(r);
}

static unsigned bits(unsigned m) { return (m & 1) + (m >> 1 & 1); }

/* Write the pending motion (relative distance, absolute position) into the ring, in front of the event
 * that needs it. False: no room. */
static bool flush_position(struct inring *r)
{
    unsigned need = bits(r->rel_dirty) + bits(r->abs_dirty) + 1;
    if (count(r) + need > INRING_SIZE - INRING_RESERVE) return false;
    uint8_t kind = r->rel_dirty ? r->rel_kind : r->abs_kind;
    for (unsigned a = 0; a < 2; a++)
        if (r->rel_dirty & (1u << a)) { store(r, EV_REL, (uint16_t)a, (uint32_t)r->rel[a], r->rel_kind, r->move_us); r->rel[a] = 0; }
    for (unsigned a = 0; a < 2; a++)
        if (r->abs_dirty & (1u << a)) store(r, EV_ABS, (uint16_t)a, r->abs[a], r->abs_kind, r->move_us);
    store(r, EV_SYN, 0, 0, kind, r->move_us);
    r->abs_dirty = r->rel_dirty = 0;
    return true;
}

void inring_put(struct inring *r, const struct vinput_event *e)
{
    if (e->type == EV_SYN) return;
    if (e->type == EV_KEY && e->value == 2) return;         /* the device's own repeat */
    if (e->type == EV_ABS && e->code < 2) {
        if (r->abs_dirty & (1u << e->code)) r->merged_moves++;
        r->abs[e->code] = e->value;
        r->abs_dirty |= (uint8_t)(1u << e->code);
        r->abs_kind = e->kind;
        r->move_us = e->us;
        return;
    }
    if (e->type == EV_REL && e->code < 2) {
        if (r->rel_dirty & (1u << e->code)) r->merged_moves++;
        r->rel[e->code] += (int32_t)e->value;
        r->rel_dirty |= (uint8_t)(1u << e->code);
        r->rel_kind = e->kind;
        r->move_us = e->us;
        return;
    }
    /* A button or wheel event of the pointer: it happened at the position we hold, so that goes first */
    bool own_motion = (r->abs_dirty && e->kind == r->abs_kind) || (r->rel_dirty && e->kind == r->rel_kind);
    if (own_motion && !flush_position(r)) r->late_positions++;
    bool release = e->type == EV_KEY && e->value == 0;
    if (count(r) >= INRING_SIZE) { if (release) r->lost_releases++; else r->dropped_presses++; return; }
    if (!release && count(r) >= INRING_SIZE - INRING_RESERVE) { r->dropped_presses++; return; }
    store(r, e->type, e->code, e->value, e->kind, e->us);
}

bool inring_get(struct inring *r, struct vinput_event *out)
{
    if (!r->emit) {
        if (count(r)) {
            struct vinput_event *slot = &r->ev[r->tail++ % INRING_SIZE];
            *out = *slot;
            *slot = (struct vinput_event){ 0 };     /* key codes do not stay behind in the ring */
            return true;
        }
        if (!r->abs_dirty && !r->rel_dirty) return false;
        r->emit = r->rel_dirty ? r->rel_kind : r->abs_kind; /* nothing else waiting: hand out the pending motion */
    }
    for (unsigned a = 0; a < 2; a++)
        if (r->rel_dirty & (1u << a)) {
            r->rel_dirty &= (uint8_t)~(1u << a);
            *out = (struct vinput_event){ .type = EV_REL, .code = (uint16_t)a, .value = (uint32_t)r->rel[a], .kind = r->rel_kind, .us = r->move_us };
            r->rel[a] = 0;
            return true;
        }
    for (unsigned a = 0; a < 2; a++)
        if (r->abs_dirty & (1u << a)) {
            r->abs_dirty &= (uint8_t)~(1u << a);
            *out = (struct vinput_event){ .type = EV_ABS, .code = (uint16_t)a, .value = r->abs[a], .kind = r->abs_kind, .us = r->move_us };
            return true;
        }
    *out = (struct vinput_event){ .type = EV_SYN, .kind = r->emit, .us = r->move_us };
    r->emit = 0;
    return true;
}
