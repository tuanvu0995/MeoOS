/* Which output of the sound device is used: the rule, apart from any hardware (no kernel dependency; tested by
 * tests/host/test_route.c). See docs/system/audio-design.md, "Outputs". */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "audio.h"

struct route {
    uint8_t current;                        /* id of the output in use, 0: none */
    uint8_t plugged;                        /* bit 'id': it was plugged in at the last look */
    bool    looked;                         /* there has been a look */
    char    saved[AUDIO_PORT_KIND_LEN];     /* the saved choice at the last look */
};

/* A choice by hand of output 'id': the name to save, NULL when there is none plugged in with that id. A held
 * output can be chosen; *unhold is then true, and the caller takes off what holds it. */
const char *route_choose(const struct audio_port *p, int n, int id, bool *unhold);
/* The name an output kind is saved under: "speakers", "headphones" or "monitor" */
const char *route_kind_name(enum audio_port_kind kind);
/* A held output counts as not there. The output to use among the 'n' of 'p', given the saved choice ("auto" or a kind's name). In this order:
 * headphones that have just been plugged in; a saved choice that has just been changed or plugged in; the output
 * in use while it stays plugged; the saved choice; else headphones, speakers, a monitor. 0 when nothing is
 * plugged in. Sets and returns r->current. */
unsigned route_pick(struct route *r, const struct audio_port *p, int n, const char *saved);
