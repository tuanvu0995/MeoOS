/* The tests of a machine before programs without root may draw on it (docs/graphics/intel-render-design.md, "Before a program
 * without root may submit"). The kernel builds every batch; each stands for programs of its own with files of its
 * own, and nothing a failed test does can harm more than those. */
#pragma once
#include <stdint.h>
#include "execlists.h"

#define GPUTEST_PASS    0
#define GPUTEST_FAIL    1       /* the machine did not do what is needed: it stays root only */

/* 'engine' is what submits, 'e' the back end below it. Both engines' classes are tried by the caller. Returns one of
 * the two above, or -errno: the test could not be made, nothing is known. Each finding goes to say(). */
struct gputest {
    struct igd_execlists *e;
    const struct igd_engine *engine;
    const struct igd_mem *mem;
    void (*say)(void *ctx, const char *what, uint32_t value);
    void *ctx;
};

/* A batch that waits for ever and one that loops for ever: each is stopped, only its context is banned, and another
 * program draws before and after. */
int igd_hang_test(const struct gputest *t, uint8_t engine_class);
/* Data registers and memory one program leaves are not read by the next. */
int igd_isolation_test(const struct gputest *t, uint8_t engine_class);
/* A privileged register of the engine from a batch, a suspended power flush, a request to wake a power well and
 * interrupts: refused, taken back or harmless. */
int igd_special_test(const struct gputest *t, uint8_t engine_class);
/* The deny bit of the FORCE_TO_NONPRIV slots keeps a batch from a register of the position engine by every path tried,
 * and from reading the two it is there for; no batch rewrites a slot. Never writes those two. -C3_EIO also when a path
 * or an answer proves nothing, -C3_EBUSY while another program has a context on the GPU. Normal mode: some 120 batches. */
int igd_deny_test(const struct gputest *t, uint8_t engine_class);
/* Only log what the registers of that test hold. Not read only: its one batch takes the engines over. */
int igd_deny_look(const struct gputest *t);
