/* The states of a "frame shown" request: see gui/frameshown.h. */
#include <string.h>
#include "frameshown.h"

int fr_ask(struct frame_req *r, uint32_t now_ms)
{
    if (r->state != FR_IDLE) return -1;
    r->serial = r->serial >= 0x7FFFFFFF ? 1 : r->serial + 1;
    r->state = FR_ASKED;
    r->drop = false;
    r->since_ms = now_ms;
    return (int)r->serial;
}

bool fr_pending(const struct frame_req *r) { return r->state > FR_IDLE && r->state < FR_DONE; }

void fr_collect(struct frame_req *r) { if (r->state == FR_ASKED && !r->drop) r->state = FR_COLLECTED; }

void fr_hide(struct frame_req *r) { if (r->state == FR_COLLECTED) r->state = FR_ASKED; }

void fr_sent(struct frame_req *r, uint8_t via, uint32_t mark)
{
    if (r->state != FR_COLLECTED) return;
    r->state = FR_SENT;
    r->via = via;
    r->mark = mark;
}

void fr_unsent(struct frame_req *r) { if (r->state == FR_SENT) r->state = FR_COLLECTED; }

void fr_finish(struct frame_req *r, uint8_t answer, uint64_t when_us, uint32_t now_ms)
{
    if (!fr_pending(r)) return;
    r->state = FR_DONE;
    r->answer = answer;
    r->when_us = when_us;
    r->since_ms = now_ms;
    r->passed = 0;
}

bool fr_expired(const struct frame_req *r, uint32_t now_ms, bool hidden)
{
    if (!fr_pending(r)) return false;
    if (r->drop) return true;
    uint32_t age = now_ms - r->since_ms;
    return age >= (hidden && r->state == FR_ASKED ? FR_HIDDEN_MS : FR_LOST_MS);
}

bool fr_due(const struct frame_req *r, bool queue_empty, uint32_t now_ms)
{
    return r->state == FR_DONE && (queue_empty || r->passed >= FR_PASS_MAX || now_ms - r->since_ms >= FR_PASS_MS);
}

void fr_passed(struct frame_req *r) { if (r->state == FR_DONE && r->passed < FR_PASS_MAX) r->passed++; }

bool fr_claim(struct frame_req *r, uint32_t serial)
{
    if (r->serial != serial) return true;
    if (fr_pending(r)) return false;
    r->state = FR_IDLE;
    return true;
}

void fr_take(struct frame_req *r, struct win_event *ev, uint32_t period_us)
{
    memset(ev, 0, sizeof(*ev));
    ev->type = WIN_EV_FRAME;
    ev->down = r->answer;
    ev->x = (int32_t)period_us;
    ev->y = (int32_t)(uint32_t)(r->when_us >> 32);
    ev->key = r->serial;
    ev->ch = (uint32_t)r->when_us;
    r->state = FR_IDLE;
}
