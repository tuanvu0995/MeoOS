/* The table behind "one instance per app": see instances.h. */
#include "instances.h"
#include <string.h>

void inst_drop(struct inst *e) { memset(e, 0, sizeof(*e)); }      /* also wipes the file names */

void inst_expire(struct inst_table *t, uint32_t now_ms, inst_alive_fn alive, inst_lost_fn lost)
{
    for (int i = 0; i < INST_SLOTS; i++) {
        struct inst *e = &t->e[i];
        if (!e->used) continue;
        bool ended = e->pid && !alive(e->pid, e->serial);
        bool too_slow = !e->windowed && now_ms - e->since_ms > INST_START_MS;
        if (!ended && !too_slow && !(e->windowed && !e->count)) continue;
        if (e->count && lost) lost(e);
        inst_drop(e);
    }
}

struct inst *inst_add(struct inst_table *t, const char *app, int uid, uint32_t now_ms)
{
    if (strlen(app) >= INST_APP_MAX) return NULL;
    for (int i = 0; i < INST_SLOTS; i++) {
        struct inst *e = &t->e[i];
        if (e->used) continue;
        e->used = true;
        strcpy(e->app, app);        /* the length was checked above */
        e->uid = uid;
        e->since_ms = now_ms;
        return e;
    }
    return NULL;
}

void inst_bind(struct inst *e, int pid, uint32_t serial)
{
    e->pid = pid;
    e->serial = serial;
}

struct inst *inst_starting(struct inst_table *t, const char *app, int uid)
{
    for (int i = 0; i < INST_SLOTS; i++) {
        struct inst *e = &t->e[i];
        if (e->used && !e->windowed && e->uid == uid && !strcmp(e->app, app)) return e;
    }
    return NULL;
}

struct inst *inst_by_task(struct inst_table *t, int pid, uint32_t serial)
{
    for (int i = 0; i < INST_SLOTS; i++) {
        struct inst *e = &t->e[i];
        if (e->used && e->pid == pid && e->serial == serial) return e;
    }
    return NULL;
}

int inst_queue(struct inst *e, const char *arg, const char *dir)
{
    size_t n = strlen(arg) + 1, d = strlen(dir) + 1;
    if (n + d > INST_ARG_MAX || e->count >= INST_OPENS || n + d > (size_t)(INST_TEXT_MAX - e->used_bytes)) return -1;
    memcpy(e->open + e->used_bytes, arg, n);
    memcpy(e->open + e->used_bytes + n, dir, d);
    e->used_bytes += (int)(n + d);
    e->count++;
    return 0;
}

const char *inst_oldest(const struct inst *e) { return e->count ? e->open : ""; }

int inst_take(struct inst *e, char *out, size_t max)
{
    if (!e->count) return 0;
    char *s = e->open;
    size_t n = strlen(s), both = n + 1 + strlen(s + n + 1) + 1;
    if (both > max) return -1;
    memcpy(out, s, both);
    e->used_bytes -= (int)both;
    memmove(s, s + both, (size_t)e->used_bytes);
    memset(s + e->used_bytes, 0, both);             /* no file name stays behind */
    e->count--;
    return (int)n;
}

int inst_first_word(const char *line, char *out, size_t max)
{
    size_t n = 0;
    bool quoted = false;
    while (*line == ' ') line++;
    for (; *line && (quoted || *line != ' '); line++) {
        if (*line == '\'') { quoted = !quoted; continue; }
        if (*line == '\\' && !quoted && line[1]) line++;
        if (n + 1 >= max) return -1;
        out[n++] = *line;
    }
    if (!max) return -1;
    out[n] = 0;
    return (int)n;
}
