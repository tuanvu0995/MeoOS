/* gpu_sched.h */
#include <string.h>
#include "gpu_sched.h"

static struct gpu_sched_owner *find(const struct gpu_sched *s, uint32_t key)
{
    for (int i = 0; i < GPU_SCHED_OWNERS; i++)
        if (s->owner[i].used && s->owner[i].key == key) return (struct gpu_sched_owner *)&s->owner[i];
    return NULL;
}

static bool queued(const struct gpu_sched *s, uint32_t owner)
{
    for (int i = 0; i < GPU_SCHED_JOBS; i++)
        if (s->job[i].used && s->job[i].owner == owner) return true;
    return false;
}

/* The program's entry, made if there is room: an entry that holds nothing anybody needs is given up */
static struct gpu_sched_owner *owner_entry(struct gpu_sched *s, uint32_t key, uint64_t now)
{
    struct gpu_sched_owner *o = find(s, key);
    if (o) return o;
    for (int i = 0; i < GPU_SCHED_OWNERS && !o; i++)
        if (!s->owner[i].used) o = &s->owner[i];
    for (int i = 0; i < GPU_SCHED_OWNERS && !o; i++) {
        struct gpu_sched_owner *c = &s->owner[i];
        if (!queued(s, c->key) && now >= c->refused_until &&
            (!c->hangs || now - c->hang_from >= GPU_SCHED_HANG_US)) o = c;
    }
    if (!o) return NULL;
    memset(o, 0, sizeof(*o));
    o->used = true;
    o->key = key;
    o->time = s->floor;
    return o;
}

int gpu_sched_add(struct gpu_sched *s, uint32_t owner, bool composer, const void *stream, uint64_t now)
{
    for (int i = 0; i < GPU_SCHED_JOBS; i++) {
        if (s->job[i].used) continue;
        struct gpu_sched_owner *o = owner_entry(s, owner, now);
        if (o && !queued(s, owner) && o->time < s->floor) o->time = s->floor;   /* no credit for being away */
        s->job[i] = (struct gpu_sched_job){ .used = true, .composer = composer, .owner = owner, .stream = stream,
                                            .ticket = ++s->tickets };
        return i;
    }
    return -1;
}

static bool oldest_of_stream(const struct gpu_sched *s, int slot)
{
    for (int i = 0; i < GPU_SCHED_JOBS; i++)
        if (s->job[i].used && s->job[i].stream == s->job[slot].stream && s->job[i].ticket < s->job[slot].ticket)
            return false;
    return true;
}

static uint64_t time_of(const struct gpu_sched *s, uint32_t owner)
{
    const struct gpu_sched_owner *o = find(s, owner);
    return o ? o->time : 0;
}

int gpu_sched_pick(struct gpu_sched *s, bool (*ready)(void *arg, int slot), void *arg)
{
    int best[2] = { -1, -1 };                       /* [1]: of the composer's */
    for (int i = 0; i < GPU_SCHED_JOBS; i++) {
        const struct gpu_sched_job *j = &s->job[i];
        if (!j->used || j->running || !oldest_of_stream(s, i) || !ready(arg, i)) continue;
        int *b = &best[j->composer];
        if (*b >= 0) {
            uint64_t theirs = time_of(s, s->job[*b].owner), mine = time_of(s, j->owner);
            if (mine > theirs || (mine == theirs && j->ticket > s->job[*b].ticket)) continue;
        }
        *b = i;
    }
    bool composer = best[1] >= 0 && (best[0] < 0 || s->passed < GPU_SCHED_COMPOSER_RUN);
    int at = best[composer];
    if (at < 0) return -1;
    s->job[at].running = true;
    s->passed = composer && best[0] >= 0 ? s->passed + 1 : 0;
    if (!composer) s->floor = time_of(s, s->job[at].owner);    /* the composer's time says nothing about others */
    return at;
}

void gpu_sched_done(struct gpu_sched *s, int slot, uint64_t used_us, bool hung, uint64_t now)
{
    uint32_t key = s->job[slot].owner;
    struct gpu_sched_owner *o = find(s, key);
    if (!o && hung) o = owner_entry(s, key, now);
    s->job[slot].used = s->job[slot].running = false;
    if (!o) return;
    o->time += used_us;
    if (!hung) return;
    if (!o->hangs || now - o->hang_from >= GPU_SCHED_HANG_US) o->hangs = 0, o->hang_from = now;
    if (++o->hangs >= GPU_SCHED_HANGS) o->refused_until = now + GPU_SCHED_HANG_US;
}

bool gpu_sched_refused(const struct gpu_sched *s, uint32_t owner, uint64_t now)
{
    const struct gpu_sched_owner *o = find(s, owner);
    return o && now < o->refused_until;
}

bool gpu_sched_has(const struct gpu_sched *s, const void *stream)
{
    for (int i = 0; i < GPU_SCHED_JOBS; i++)
        if (s->job[i].used && s->job[i].stream == stream) return true;
    return false;
}

bool gpu_sched_empty(const struct gpu_sched *s)
{
    for (int i = 0; i < GPU_SCHED_JOBS; i++)
        if (s->job[i].used) return false;
    return true;
}
