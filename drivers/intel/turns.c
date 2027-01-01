/* turns.h */
#include <stddef.h>
#include "turns.h"

static struct turns_owner *find(const struct igd_turns *s, uint32_t key)
{
    for (int i = 0; i < TURNS_OWNERS; i++)
        if (s->owner[i].used && s->owner[i].key == key) return (struct turns_owner *)&s->owner[i];
    return NULL;
}

/* The program's entry, made if there is room: one that holds nothing is given up */
static struct turns_owner *entry(struct igd_turns *s, uint32_t key)
{
    struct turns_owner *o = find(s, key);
    if (o) return o;
    for (int i = 0; i < TURNS_OWNERS && !o; i++)
        if (!s->owner[i].used || !s->owner[i].bytes) o = &s->owner[i];
    if (!o) return NULL;
    *o = (struct turns_owner){ .used = true, .key = key };
    return o;
}

bool turns_take(struct igd_turns *s, uint32_t key, uint64_t bytes, uint64_t limit)
{
    struct turns_owner *o = entry(s, key);
    if (!o || bytes > limit || o->bytes > limit - bytes) return false;
    o->bytes += bytes;
    return true;
}

void turns_give(struct igd_turns *s, uint32_t key, uint64_t bytes)
{
    struct turns_owner *o = find(s, key);
    if (o) o->bytes -= bytes < o->bytes ? bytes : o->bytes;
}
