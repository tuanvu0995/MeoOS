/* include/cpupolicy.h. Pure: no hardware, no kernel calls. */
#include "cpupolicy.h"

#define FULL_LOAD           800u        /* per mille of busy time from which the highest level is asked for */

unsigned perf_for_load(const struct cpu_perf_range *r, unsigned busy_permille)
{
    if (busy_permille >= FULL_LOAD) return r->highest;
    unsigned span = r->base - r->lowest;
    return r->lowest + (span * busy_permille + FULL_LOAD - 1) / FULL_LOAD;
}

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

enum idle_mode idle_mode(const char *setting)
{
    if (setting && same(setting, "deep")) return IDLE_DEEP;
    if (setting && same(setting, "light")) return IDLE_LIGHT;
    return IDLE_AUTO;
}

bool idle_deep(enum idle_mode mode, bool possible, bool tried)
{
    if (!possible) return false;
    switch (mode) {
    case IDLE_DEEP:  return true;
    case IDLE_LIGHT: return false;
    case IDLE_AUTO:  return tried;
    }
    return false;
}
