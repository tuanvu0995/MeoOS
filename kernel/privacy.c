/* The state behind the privacy indicator (include/privacy.h, docs/ui/privacy-indicator.md): a small fixed table
 * of who uses what, under the kernel lock. Nothing here sleeps or calls out. Host test: tests/host/privacy_test.c. */
#include "kernel.h"
#include "privacy.h"

#define HOLD_US ((uint64_t)PRIV_HOLD_MS * 1000u)

/* An entry is free when count is 0 and its hold time is over */
static struct entry {
    char     id[PRIV_ID_MAX];
    int      uid, kind;
    uint32_t count;             /* begins without their end */
    uint64_t until;             /* count 0: still listed until this time */
} table[PRIV_ENTRIES];

/* What the table cannot say: begins that found no slot and their ends to come, and the hold time of each
 * kind, which holds also when its entry was given to another app */
static uint32_t unnamed[PRIV_KINDS];
static uint64_t kind_until[PRIV_KINDS];
static uint32_t version;

static bool listed(const struct entry *e, uint64_t now) { return e->count || now < e->until; }

static struct entry *find(int kind, const char *id, int uid)
{
    for (int i = 0; i < PRIV_ENTRIES; i++) {
        struct entry *e = &table[i];
        if ((e->count || e->until) && e->kind == kind && e->uid == uid && !strcmp(e->id, id)) return e;
    }
    return NULL;
}

/* A free slot, else the held one that runs out first (its kind keeps its own hold time); NULL when every
 * slot is in use */
static struct entry *take_slot(uint64_t now)
{
    struct entry *oldest = NULL;
    for (int i = 0; i < PRIV_ENTRIES; i++) {
        struct entry *e = &table[i];
        if (!listed(e, now)) return e;
        if (!e->count && (!oldest || e->until < oldest->until)) oldest = e;
    }
    return oldest;
}

/* The name as it is kept */
static void name_of(char out[PRIV_ID_MAX], const char *app_id)
{
    strlcpy(out, app_id && app_id[0] ? app_id : "unknown", PRIV_ID_MAX);
}

void privacy_begin(int kind, const char *app_id, int uid)
{
    if (kind < 0 || kind >= PRIV_KINDS) return;
    char id[PRIV_ID_MAX];
    name_of(id, app_id);
    irq_state_t f = arch_irq_save();
    uint64_t now = platform_time_us();
    struct entry *e = find(kind, id, uid);
    if (!e && (e = take_slot(now))) {
        *e = (struct entry){ .uid = uid, .kind = kind };
        memcpy(e->id, id, sizeof(e->id));
    }
    if (e) e->count++;
    else unnamed[kind]++;
    version++;
    arch_irq_restore(f);
    if (gui_wake) gui_wake();
}

void privacy_end(int kind, const char *app_id, int uid)
{
    if (kind < 0 || kind >= PRIV_KINDS) return;
    char id[PRIV_ID_MAX];
    name_of(id, app_id);
    irq_state_t f = arch_irq_save();
    uint64_t until = platform_time_us() + HOLD_US;
    struct entry *e = find(kind, id, uid);
    bool ended = false;
    if (e && e->count) {
        if (!--e->count) e->until = until;
        ended = true;
    } else if (unnamed[kind]) {
        unnamed[kind]--;
        ended = true;
    }                                   /* else: an end without a begin changes nothing */
    if (ended) {
        kind_until[kind] = until;
        version++;
    }
    arch_irq_restore(f);
    if (ended && gui_wake) gui_wake();
}

/* Is name i of the table one that an earlier entry of the kind has already given? */
static bool repeated(int i, uint64_t now)
{
    for (int k = 0; k < i; k++)
        if (listed(&table[k], now) && table[k].kind == table[i].kind && !strcmp(table[k].id, table[i].id)) return true;
    return false;
}

int privacy_active(int kind, char ids[][PRIV_ID_MAX], int max)
{
    if (kind < 0 || kind >= PRIV_KINDS) return 0;
    irq_state_t f = arch_irq_save();
    uint64_t now = platform_time_us();
    int n = 0;
    for (int i = 0; i < PRIV_ENTRIES; i++) {
        if (table[i].kind != kind || !listed(&table[i], now) || repeated(i, now)) continue;
        if (n < max) memcpy(ids[n], table[i].id, PRIV_ID_MAX);
        n++;
    }
    if (unnamed[kind] || (!n && now < kind_until[kind])) {
        if (n < max) strlcpy(ids[n], PRIV_OTHERS, PRIV_ID_MAX);
        n++;
    }
    arch_irq_restore(f);
    return n;
}

uint32_t privacy_next_ms(void)
{
    uint64_t next = 0;
    irq_state_t f = arch_irq_save();
    uint64_t now = platform_time_us();
    for (int i = 0; i < PRIV_ENTRIES; i++)
        if (!table[i].count && table[i].until && (!next || table[i].until < next)) next = table[i].until;
    for (int k = 0; k < PRIV_KINDS; k++)
        if (kind_until[k] && (!next || kind_until[k] < next)) next = kind_until[k];
    arch_irq_restore(f);
    if (!next) return UINT32_MAX;
    return next > now ? (uint32_t)((next - now + 999) / 1000) : 1;
}

uint32_t privacy_version(void)
{
    irq_state_t f = arch_irq_save();
    uint64_t now = platform_time_us();
    for (int i = 0; i < PRIV_ENTRIES; i++)
        if (!table[i].count && table[i].until && now >= table[i].until) {
            table[i].until = 0;
            version++;
        }
    for (int k = 0; k < PRIV_KINDS; k++)
        if (kind_until[k] && now >= kind_until[k]) {
            kind_until[k] = 0;
            version++;
        }
    uint32_t v = version;
    arch_irq_restore(f);
    return v;
}
