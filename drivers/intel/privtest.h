/* The permission test (docs/graphics/intel-render-design.md, "The permission test"): does this GPU keep a batch of a
 * program from doing what only the driver may? The kernel builds the batch; every target is chosen so that a check
 * that fails changes nothing that matters. */
#pragma once
#include <stdint.h>
#include "execlists.h"

#define PRIV_BLOCKED    0       /* every attempt was stopped, and the batch ran to its end */
#define PRIV_OPEN       1       /* at least one got through */

/* 'engine' is what submits (the guarded one where there is one), 'e' the back end below it. The result, or -errno:
 * the test could not be made, and nothing is known. Each finding goes to say(). */
int igd_priv_test(struct igd_execlists *e, const struct igd_engine *engine, const struct igd_mem *mem,
                  uint8_t engine_class, void (*say)(void *ctx, const char *what, uint32_t value), void *ctx);
