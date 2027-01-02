/* Which of the drivers that are there fit the devices of this machine (include/kmod.h, docs/drivers/gpu-driver-module.md).
 * No hardware and no kernel state in here: tests/host/driver_match_test.c runs it on the development computer. */
#include "kmod.h"
#include <string.h>

enum { FIT_NONE, FIT_CLASS, FIT_EXACT };

/* How well the candidate fits. Its list may lie in a file, at any address. */
static int fit(const struct driver_candidate *c, const struct driver_device *have)
{
    int best = FIT_NONE;
    for (uint32_t i = 0; i < c->ndevices; i++) {
        struct driver_device want;
        memcpy(&want, c->devices + i * sizeof(want), sizeof(want));
        if (!device_matches(&want, have)) continue;
        int f = want.fields & DEVICE_DEVICE_ID ? FIT_EXACT : FIT_CLASS;
        if (f > best) best = f;
    }
    return best;
}

static bool has_usb(const struct driver_candidate *c)
{
    for (uint32_t i = 0; i < c->ndevices; i++) {
        struct driver_device want;
        memcpy(&want, c->devices + i * sizeof(want), sizeof(want));
        if (want.bus == DEVICE_BUS_USB) return true;
    }
    return false;
}

/* Is a before b for this device? Both fit. */
static bool before(const struct driver_candidate *a, const struct driver_candidate *b, const struct driver_device *have)
{
    if (a->in_kernel != b->in_kernel) return a->in_kernel;
    int fa = fit(a, have), fb = fit(b, have);
    if (fa != fb) return fa > fb;
    if (a->order != b->order) return a->order < b->order;
    if (a->additional != b->additional) return !a->additional;
    return strcmp(a->name, b->name) < 0;
}

void drivers_choose(struct driver_candidate *c, unsigned n, const struct driver_device *have, unsigned nhave)
{
    for (unsigned i = 0; i < n; i++) {
        bool any = has_usb(&c[i]);
        for (unsigned d = 0; d < nhave && !any; d++) any = fit(&c[i], &have[d]) != FIT_NONE;
        c[i].fits = any;
        c[i].rival = NULL;
    }
    /* Device by device, and a loser is out at once: one of any two rivals always stays */
    for (unsigned d = 0; d < nhave; d++) {
        const struct driver_candidate *best = NULL;
        for (unsigned i = 0; i < n; i++)
            if (c[i].fits && !c[i].rival && fit(&c[i], &have[d]) && (!best || before(&c[i], best, &have[d]))) best = &c[i];
        for (unsigned i = 0; i < n && best; i++)
            if (c[i].fits && !c[i].rival && &c[i] != best && fit(&c[i], &have[d])) c[i].rival = best->name;
    }
    /* One that lost only to a driver that lost another device itself */
    for (unsigned i = 0; i < n; i++) {
        const char *rival = NULL;
        if (!c[i].rival) continue;
        for (unsigned k = 0; k < n && !rival; k++)
            for (unsigned d = 0; d < nhave && !rival && c[k].fits && !c[k].rival; d++)
                if (fit(&c[i], &have[d]) && fit(&c[k], &have[d])) rival = c[k].name;
        c[i].rival = rival;
    }
}
