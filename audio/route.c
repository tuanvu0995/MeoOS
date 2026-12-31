/* The choice of the output: see route.h. */
#include "route.h"
#include <string.h>

const char *route_kind_name(enum audio_port_kind kind)
{
    return kind == AUDIO_PORT_HEADPHONES ? "headphones" : kind == AUDIO_PORT_MONITOR ? "monitor" : "speakers";
}

const char *route_choose(const struct audio_port *p, int n, int id, bool *unhold)
{
    *unhold = false;
    for (int i = 0; i < n; i++) {
        if (p[i].id != id || !p[i].plugged) continue;
        *unhold = p[i].held;
        return route_kind_name((enum audio_port_kind)p[i].kind);
    }
    return NULL;
}

static const struct audio_port *by_kind(const struct audio_port *p, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (p[i].plugged && !p[i].held && !strcmp(route_kind_name((enum audio_port_kind)p[i].kind), name)) return &p[i];
    return NULL;
}

unsigned route_pick(struct route *r, const struct audio_port *p, int n, const char *saved)
{
    uint8_t plugged = 0;
    for (int i = 0; i < n; i++)
        if (p[i].plugged && !p[i].held) plugged |= (uint8_t)(1u << p[i].id);
    uint8_t fresh = r->looked ? (uint8_t)(plugged & ~r->plugged) : 0;
    bool changed = r->looked && strncmp(r->saved, saved, sizeof(r->saved) - 1);

    const struct audio_port *take = NULL, *want = by_kind(p, n, saved);
    for (int i = 0; i < n && !take; i++)
        if (p[i].kind == AUDIO_PORT_HEADPHONES && (fresh & (1u << p[i].id))) take = &p[i];
    if (!take && want && (changed || (fresh & (1u << want->id)))) take = want;
    if (!take && !(plugged & (1u << r->current))) {
        static const char *const order[] = { "headphones", "speakers", "monitor" };
        take = want;
        for (unsigned i = 0; i < 3 && !take; i++) take = by_kind(p, n, order[i]);
        if (!take) r->current = 0;
    }
    if (take) r->current = take->id;

    r->plugged = plugged;
    r->looked = true;
    size_t len = strlen(saved);
    if (len >= sizeof(r->saved)) len = sizeof(r->saved) - 1;
    memcpy(r->saved, saved, len);
    r->saved[len] = 0;
    return r->current;
}
