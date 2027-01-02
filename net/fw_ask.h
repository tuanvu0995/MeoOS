/* When an app may put the question about a port in front of the user (docs/network/firewall.md, "Ports of apps"). No
 * kernel dependencies, so that tests/host/firewall_test.c tests it. Nothing here locks: that is the caller's job. */
#pragma once
#include "fw_core.h"

struct fw_asks {
    struct fw_grant refused[FW_MAX_GRANTS];             /* what the user said no to; port 0: free */
    struct { char app[FW_NAME_MAX]; uint16_t uid; uint32_t since, ms; uint8_t dismissed; bool used; } quiet[FW_MAX_GRANTS];
    struct { char app[FW_NAME_MAX]; uint16_t uid; int pid; uint32_t serial; bool used; } asking[FW_MAX_GRANTS];
    int next_refused, next_quiet;
};

/* FW_ASK_NONE: the question was closed without an answer */
enum fw_answer { FW_ASK_YES, FW_ASK_NO, FW_ASK_NONE };
enum fw_turn {
    FW_TURN_ASK,                     /* show the question now, then call fw_ask_end() */
    FW_TURN_WAIT,                    /* another question of this app and user is open: try again shortly */
    FW_TURN_REFUSED,                 /* refused without a question */
};

/* One open question per app and user, whatever the port: a no then stops the others before they are shown.
 * 'alive' says whether the task that holds a turn still runs, so that a killed one does not keep it. */
enum fw_turn fw_ask_begin(struct fw_asks *a, const struct fw_grant *g, uint32_t now_ms, int pid, uint32_t serial,
                          bool (*alive)(int pid, uint32_t serial));
void fw_ask_end(struct fw_asks *a, const struct fw_grant *g, enum fw_answer answer, uint32_t now_ms);
/* The app's permission changed: what the user said before no longer counts */
void fw_ask_forget(struct fw_asks *a, const char *app, uint16_t uid);
