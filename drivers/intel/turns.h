/* How much GPU memory each program has (docs/graphics/intel-render-design.md, "Sharing the GPU"). A program is named by a
 * number the kernel gives (its user and application). Whose turn it is to run, and a program that keeps hanging
 * the engine, are the core's job queue (proc/gpu_sched.h). Plain bookkeeping: the caller serialises the calls. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TURNS_OWNERS        64          /* programs that can hold memory at one time */

struct turns_owner {
    uint32_t key;
    bool used;
    uint64_t bytes;                     /* GPU memory it has made */
};

struct igd_turns {
    struct turns_owner owner[TURNS_OWNERS];
};

/* False: the program would go over 'limit', or too many programs hold memory. */
bool turns_take(struct igd_turns *s, uint32_t key, uint64_t bytes, uint64_t limit);
void turns_give(struct igd_turns *s, uint32_t key, uint64_t bytes);
