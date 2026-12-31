/* The memory behind the question about a port (net/fw_ask.h). No kernel dependencies. */
#include "fw_ask.h"
#include <string.h>

/* After a no, the app is not asked about any port for a while: otherwise it could ask for one after another.
 * After a question closed without an answer the while is short, until that happens three times in a row. */
#define QUIET_MS     300000u
#define DISMISSED_MS 10000u
#define DISMISSALS   3

static bool same_app(const char *app, uint16_t uid, const struct fw_grant *g) { return uid == g->uid && !strcmp(app, g->app); }

/* The record of this app and user, or -1 */
static int quiet_of(const struct fw_asks *a, const struct fw_grant *g)
{
    for (int i = 0; i < FW_MAX_GRANTS; i++)
        if (a->quiet[i].used && same_app(a->quiet[i].app, a->quiet[i].uid, g)) return i;
    return -1;
}

static bool is_quiet(const struct fw_asks *a, const struct fw_grant *g, uint32_t now)
{
    int i = quiet_of(a, g);
    return i >= 0 && now - a->quiet[i].since < a->quiet[i].ms;
}

/* Did the user say no to exactly this, or to the narrower of it? */
static bool was_refused(const struct fw_asks *a, const struct fw_grant *g)
{
    for (int i = 0; i < FW_MAX_GRANTS; i++) {
        const struct fw_grant *r = &a->refused[i];
        if (r->port == g->port && r->proto == g->proto && (g->any_source || !r->any_source) &&
            same_app(r->app, r->uid, g)) return true;
    }
    return false;
}

enum fw_turn fw_ask_begin(struct fw_asks *a, const struct fw_grant *g, uint32_t now_ms, int pid, uint32_t serial,
                          bool (*alive)(int pid, uint32_t serial))
{
    if (was_refused(a, g) || is_quiet(a, g, now_ms)) return FW_TURN_REFUSED;
    int free = -1;
    for (int i = 0; i < FW_MAX_GRANTS; i++) {
        if (a->asking[i].used && !alive(a->asking[i].pid, a->asking[i].serial)) a->asking[i].used = false;
        if (!a->asking[i].used) free = i;
        else if (same_app(a->asking[i].app, a->asking[i].uid, g)) return FW_TURN_WAIT;
    }
    if (free < 0) return FW_TURN_REFUSED;
    memcpy(a->asking[free].app, g->app, sizeof(g->app));
    a->asking[free].uid = g->uid;
    a->asking[free].pid = pid;
    a->asking[free].serial = serial;
    a->asking[free].used = true;
    return FW_TURN_ASK;
}

void fw_ask_end(struct fw_asks *a, const struct fw_grant *g, enum fw_answer answer, uint32_t now_ms)
{
    for (int i = 0; i < FW_MAX_GRANTS; i++)
        if (a->asking[i].used && same_app(a->asking[i].app, a->asking[i].uid, g)) a->asking[i].used = false;
    int i = quiet_of(a, g);
    if (answer == FW_ASK_YES) {
        if (i >= 0) a->quiet[i].used = false;
        return;
    }
    if (i < 0) {
        i = a->next_quiet;
        a->next_quiet = (i + 1) % FW_MAX_GRANTS;
        memcpy(a->quiet[i].app, g->app, sizeof(g->app));
        a->quiet[i].uid = g->uid;
        a->quiet[i].dismissed = 0;
        a->quiet[i].used = true;
    }
    if (answer == FW_ASK_NO) {
        a->refused[a->next_refused] = *g;
        a->next_refused = (a->next_refused + 1) % FW_MAX_GRANTS;
        a->quiet[i].dismissed = 0;
    } else if (a->quiet[i].dismissed < DISMISSALS) {
        a->quiet[i].dismissed++;
    }
    a->quiet[i].since = now_ms;
    a->quiet[i].ms = answer == FW_ASK_NO || a->quiet[i].dismissed >= DISMISSALS ? QUIET_MS : DISMISSED_MS;
}

void fw_ask_forget(struct fw_asks *a, const char *app, uint16_t uid)
{
    for (int i = 0; i < FW_MAX_GRANTS; i++) {
        if (a->refused[i].uid == uid && !strcmp(a->refused[i].app, app)) a->refused[i].port = 0;
        if (a->quiet[i].uid == uid && !strcmp(a->quiet[i].app, app)) a->quiet[i].used = false;
    }
}
