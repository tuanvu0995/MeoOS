/* turns.h */
#include <string.h>
#include "turns.h"

static struct turns_owner *find(const struct igd_turns *s, uint32_t key)
{
    for (int i = 0; i < TURNS_OWNERS; i++)
        if (s->owner[i].used && s->owner[i].key == key) return (struct turns_owner *)&s->owner[i];
    return NULL;
}

static bool waiting(const struct igd_turns *s, uint32_t key)
{
    for (int i = 0; i < TURNS_SLOTS; i++)
        if (s->waiter[i].used && s->waiter[i].key == key) return true;
    return false;
}

/* The program's entry, made if there is room: an entry that holds nothing anybody needs is given up */
static struct turns_owner *entry(struct igd_turns *s, uint32_t key, uint64_t now)
{
    struct turns_owner *o = find(s, key);
    if (o) return o;
    for (int i = 0; i < TURNS_OWNERS && !o; i++)
        if (!s->owner[i].used) o = &s->owner[i];
    for (int i = 0; i < TURNS_OWNERS && !o; i++) {
        struct turns_owner *c = &s->owner[i];
        if (!c->bytes && !waiting(s, c->key) && now >= c->refused_until &&
            (!c->hangs || now - c->hang_from >= TURNS_HANG_US)) o = c;
    }
    if (!o) return NULL;
    memset(o, 0, sizeof(*o));
    o->used = true;
    o->key = key;
    o->time = s->floor;
    return o;
}

bool turns_take(struct igd_turns *s, uint32_t key, uint64_t bytes, uint64_t limit)
{
    struct turns_owner *o = entry(s, key, 0);
    if (!o || bytes > limit || o->bytes > limit - bytes) return false;
    o->bytes += bytes;
    return true;
}

void turns_give(struct igd_turns *s, uint32_t key, uint64_t bytes)
{
    struct turns_owner *o = find(s, key);
    if (o) o->bytes -= bytes < o->bytes ? bytes : o->bytes;
}

int turns_join(struct igd_turns *s, uint32_t key, uint64_t now, bool first)
{
    for (int i = 0; i < (first ? TURNS_SLOTS : TURNS_WAITERS); i++) {
        struct turns_waiter *w = &s->waiter[i];
        if (w->used && now - w->seen < TURNS_STALE_US) continue;
        if (w->used && w->running) continue;                /* at work: it does not ask meanwhile */
        w->used = false;
        struct turns_owner *o = entry(s, key, now);
        if (!o) return -1;
        if (!waiting(s, key) && o->time < s->floor) o->time = s->floor;
        *w = (struct turns_waiter){ .used = true, .first = first, .key = key, .ticket = ++s->tickets, .seen = now };
        return i;
    }
    return -1;
}

bool turns_start(struct igd_turns *s, int place, uint64_t now)
{
    struct turns_waiter *me = &s->waiter[place];
    me->seen = now;
    const struct turns_owner *mine = find(s, me->key);
    bool composer_next = s->passed < TURNS_FIRST_RUN, others = false;
    for (int i = 0; i < TURNS_SLOTS; i++) {
        const struct turns_waiter *w = &s->waiter[i];
        if (i == place || !w->used) continue;
        if (w->running) return false;
        if (now - w->seen >= TURNS_STALE_US) continue;
        others |= !w->first;
        if (w->first != me->first) {
            if (w->first == composer_next) return false;
            continue;
        }
        const struct turns_owner *o = find(s, w->key);
        uint64_t theirs = o ? o->time : 0, own = mine ? mine->time : 0;
        if (theirs < own || (theirs == own && w->ticket < me->ticket)) return false;
    }
    me->running = true;
    s->passed = me->first && others ? s->passed + 1 : 0;
    if (mine && !me->first) s->floor = mine->time;          /* the composer's time says nothing about the others' */
    return true;
}

void turns_end(struct igd_turns *s, int place, uint64_t used_us)
{
    struct turns_owner *o = find(s, s->waiter[place].key);
    if (o) o->time += used_us ? used_us : 1;
    s->waiter[place].used = s->waiter[place].running = false;
}

void turns_hung(struct igd_turns *s, uint32_t key, uint64_t now)
{
    struct turns_owner *o = entry(s, key, now);
    if (!o) return;
    if (!o->hangs || now - o->hang_from >= TURNS_HANG_US) o->hangs = 0, o->hang_from = now;
    if (++o->hangs >= TURNS_HANGS) o->refused_until = now + TURNS_HANG_US;
}

bool turns_refused(const struct igd_turns *s, uint32_t key, uint64_t now)
{
    const struct turns_owner *o = find(s, key);
    return o && now < o->refused_until;
}
