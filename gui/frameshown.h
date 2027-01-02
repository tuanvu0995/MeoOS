/* frameshown.h - one window's request to be told when a present reached the screen (docs/graphics/frame-timing.md).
 * Pure logic: gui/frameshown.c also builds on the host (tests/host/frameshown_test.c). The display server does
 * the locking: fr_ask() with interrupts masked (an app's task), everything else under its lock. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "win.h"

#define FR_HIDDEN_MS  100           /* a window nobody sees is answered this long after it asked */
#define FR_LOST_MS    1000          /* and any other at the latest after this long */
#define FR_PASS_MAX   8             /* queued events that may go past a ready answer */
#define FR_PASS_MS    16            /* or this long, one frame */

/* FR_IDLE must be 0: a new window's request is all zeroes */
enum fr_state { FR_IDLE, FR_ASKED, FR_COLLECTED, FR_SENT, FR_DONE };

struct frame_req {
    uint8_t  state;                 /* enum fr_state */
    uint8_t  answer;                /* WIN_FRAME_*, in FR_DONE */
    uint8_t  via;                   /* the display server's: which path the frame took */
    uint8_t  passed;                /* events delivered while the answer was ready */
    bool     drop;                  /* nothing of this request is to be published: answer NOT_SHOWN */
    uint32_t serial;                /* of the last request, 1 .. INT32_MAX */
    uint32_t mark;                  /* the display server's: which frame of that path */
    uint32_t since_ms;              /* when it was asked, in FR_DONE when it was answered */
    uint64_t when_us;
};

/* A new request: its serial, or -1 while one is outstanding */
int  fr_ask(struct frame_req *r, uint32_t now_ms);
/* Accepted and not answered yet */
bool fr_pending(const struct frame_req *r);
void fr_collect(struct frame_req *r);                               /* the present is in the server's hands */
void fr_hide(struct frame_req *r);                                  /* collected, but nobody can see it now */
void fr_sent(struct frame_req *r, uint8_t via, uint32_t mark);      /* a frame that holds it went out */
void fr_unsent(struct frame_req *r);                                /* that frame was lost: the next one */
void fr_finish(struct frame_req *r, uint8_t answer, uint64_t when_us, uint32_t now_ms);
/* Must it be answered NOT_SHOWN now? */
bool fr_expired(const struct frame_req *r, uint32_t now_ms, bool hidden);
/* Is the answer to be delivered before the next queued event? */
bool fr_due(const struct frame_req *r, bool queue_empty, uint32_t now_ms);
void fr_passed(struct frame_req *r);                                /* a queued event went first */
/* Is request `serial` answered? An answer that waits as an event is taken back, so no event follows: for a caller
 * that paces itself on the answer and must leave the window's events alone. A serial that is not the last one
 * asked counts as answered. */
bool fr_claim(struct frame_req *r, uint32_t serial);
/* Fill the event and take the request back to idle. button and mods are the caller's. */
void fr_take(struct frame_req *r, struct win_event *ev, uint32_t period_us);
