/* Host-side test of audio/route.c, the choice of the sound output. Run with tools/audio-test.sh. */
#include <stdio.h>
#include <string.h>
#include "../../audio/route.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

enum { SPK = 1, HP = 2, MON = 3 };

int main(void)
{
    struct audio_port p[] = {
        { .id = SPK, .kind = AUDIO_PORT_SPEAKERS, .plugged = 1 },
        { .id = HP, .kind = AUDIO_PORT_HEADPHONES, .plugged = 0 },
        { .id = MON, .kind = AUDIO_PORT_MONITOR, .plugged = 0 },
    };
    struct route r = { 0 };
    CHECK(route_pick(&r, p, 3, "auto") == SPK);
    p[1].plugged = 1;                                           /* headphones plugged in: they play */
    CHECK(route_pick(&r, p, 3, "auto") == HP);
    CHECK(route_pick(&r, p, 3, "speakers") == SPK);             /* chosen by hand */
    CHECK(route_pick(&r, p, 3, "speakers") == SPK);             /* and stays, headphones still in */
    p[1].plugged = 0;
    CHECK(route_pick(&r, p, 3, "speakers") == SPK);
    p[1].plugged = 1;                                           /* in again: the newest wish */
    CHECK(route_pick(&r, p, 3, "speakers") == HP);
    p[1].plugged = 0;                                           /* out: back to the saved one */
    CHECK(route_pick(&r, p, 3, "speakers") == SPK);
    CHECK(route_pick(&r, p, 3, "monitor") == SPK);              /* not there: nothing changes */
    p[2].plugged = 1;                                           /* the saved one appears */
    CHECK(route_pick(&r, p, 3, "monitor") == MON);
    p[2].plugged = 0;
    CHECK(route_pick(&r, p, 3, "monitor") == SPK);
    p[0].plugged = 0;
    CHECK(route_pick(&r, p, 3, "auto") == 0);
    p[2].plugged = 1;
    CHECK(route_pick(&r, p, 3, "auto") == MON);

    struct route boot = { 0 };                                  /* first look: the saved choice, else headphones */
    p[0].plugged = p[1].plugged = p[2].plugged = 1;
    CHECK(route_pick(&boot, p, 3, "auto") == HP);
    struct route again = { 0 };
    CHECK(route_pick(&again, p, 3, "monitor") == MON);
    struct route none = { 0 };
    CHECK(route_pick(&none, p, 0, "auto") == 0);

    struct route held = { 0 };                                  /* held: listed, never taken by the rule */
    p[0].plugged = p[2].plugged = 1;
    p[1].plugged = 0;
    p[2].held = 1;
    CHECK(route_pick(&held, p, 3, "monitor") == SPK && route_pick(&held, p, 3, "monitor") == SPK);
    p[0].plugged = 0;
    CHECK(route_pick(&held, p, 3, "monitor") == 0);
    p[0].plugged = 1;
    CHECK(route_pick(&held, p, 3, "monitor") == SPK);
    bool unhold;                                                /* a choice by hand */
    CHECK(route_choose(p, 3, MON, &unhold) && !strcmp(route_choose(p, 3, MON, &unhold), "monitor") && unhold);
    CHECK(!strcmp(route_choose(p, 3, SPK, &unhold), "speakers") && !unhold);
    CHECK(!route_choose(p, 3, HP, &unhold) && !route_choose(p, 3, 4, &unhold));
    p[2].held = 0;                                              /* chosen by hand: it is there again */
    CHECK(route_pick(&held, p, 3, "monitor") == MON);

    printf("route: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
