/* Notification rules and the queue of live entries (gui/notify_core.h, docs/ui/notifications.md). */
#include "notify_core.h"
#include <string.h>

void notify_copy_text(char *dst, int max, const char *src, int n)
{
    int k = 0;
    if (!src || n < 0) n = 0;
    while (k < n && k < max - 1 && src[k]) { dst[k] = (uint8_t)src[k] < 32 ? ' ' : src[k]; k++; }
    if (k < n && src[k])                                        /* cut: drop a partial character */
        while (k > 0 && ((uint8_t)src[k] & 0xC0) == 0x80) k--;
    dst[k] = 0;
    for (uint8_t *p = (uint8_t *)dst; *p; p++) {
        if (p[0] == 0x7F) p[0] = ' ';
        else if (p[0] == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) p[0] = p[1] = ' ';
        else if (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0xA8 || p[2] == 0xA9)) p[0] = p[1] = p[2] = ' ';
    }
}

bool notify_name_ok(const char *app)
{
    int n = 0;
    if (!app) return false;
    for (; app[n]; n++) {
        char c = app[n];
        if (n >= NOTIFY_APP_MAX - 1) return false;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    }
    return n > 0;
}

int notify_kind_ok(int kind) { return kind > NOTIFY_INFO && kind < NOTIFY_KINDS ? kind : NOTIFY_INFO; }

/* A button label: 1 to NOTIFY_LABEL_MAX-1 bytes, no control characters */
static bool copy_label(char *dst, const char *src)
{
    int n = 0;
    for (; src[n]; n++) {
        if (n >= NOTIFY_LABEL_MAX - 1 || (uint8_t)src[n] < 32 || src[n] == 0x7F) return false;
        dst[n] = src[n];
    }
    dst[n] = 0;
    return n > 0;
}

/* Words of a-z, 0-9 and '-' with one space between them. They become a part of a command line that the shell
 * splits, so nothing that means something to it may pass. */
static bool copy_args(char *dst, const char *src)
{
    int n = 0;
    for (; src[n]; n++) {
        char c = src[n];
        if (n >= NOTIFY_ARGS_MAX - 1) return false;
        if (c == ' ') { if (n == 0 || src[n - 1] == ' ') return false; }
        else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
        dst[n] = c;
    }
    dst[n] = 0;
    return n > 0 && src[n - 1] != ' ';
}

int live_prepare(struct live_entry *out, const struct notify_req *r)
{
    memset(out, 0, sizeof(*out));           /* the record is copied to apps whole: no stack bytes behind the texts */
    if (!r || !notify_name_ok(r->app) || (r->flags & ~(NOTIFY_F_STICKY | NOTIFY_F_ALARM))) return NOTIFY_INVAL;
    if (r->action[1] && !r->action[0]) return NOTIFY_INVAL;
    for (int i = 0; i < 2; i++)
        if (r->action[i] && !copy_label(out->action[i], r->action[i])) return NOTIFY_INVAL;
    if (r->open_args && !copy_args(out->open_args, r->open_args)) return NOTIFY_INVAL;
    notify_copy_text(out->item.app, sizeof(out->item.app), r->app, NOTIFY_APP_MAX);
    notify_copy_text(out->item.title, sizeof(out->item.title), r->title, NOTIFY_TITLE_MAX);
    notify_copy_text(out->item.body, sizeof(out->item.body), r->body, NOTIFY_BODY_MAX);
    if (!out->item.title[0]) return NOTIFY_INVAL;
    out->item.kind = (uint8_t)notify_kind_ok(r->kind);
    out->item.system = r->system;
    out->flags = r->flags;
    out->on_action = r->on_action;
    out->ctx = r->ctx;
    return NOTIFY_OK;
}

uint32_t live_add(struct live_queue *q, const struct live_entry *e)
{
    if (q->n >= NOTIFY_LIVE_MAX) return 0;
    if (++q->last_id == 0) q->last_id = 1;
    q->e[q->n] = *e;
    q->e[q->n].id = q->last_id;
    q->n++;
    return q->last_id;
}

static void drop(struct live_queue *q, int i)
{
    q->n--;
    memmove(&q->e[i], &q->e[i + 1], (size_t)(q->n - i) * sizeof(q->e[0]));
}

bool live_take(struct live_queue *q, uint32_t id, struct live_entry *out)
{
    for (int i = 0; i < q->n; i++) {
        if (q->e[i].id != id) continue;
        if (out) *out = q->e[i];
        drop(q, i);
        return true;
    }
    return false;
}

int live_alarms(const struct live_queue *q, struct notify_alarm *out, int max)
{
    int n = 0;
    for (int i = 0; i < q->n && n < max; i++) {
        const struct live_entry *e = &q->e[i];
        if (!(e->flags & NOTIFY_F_ALARM)) continue;
        struct notify_alarm *a = &out[n++];
        memset(a, 0, sizeof(*a));
        a->id = e->id;
        a->system = e->item.system != 0;
        memcpy(a->app, e->item.app, sizeof(a->app));
        memcpy(a->title, e->item.title, sizeof(a->title));
        memcpy(a->body, e->item.body, sizeof(a->body));
        memcpy(a->action, e->action, sizeof(a->action));
    }
    return n;
}

bool live_take_alarm(struct live_queue *q, uint32_t id, int button, struct live_entry *out)
{
    if (button < 0 || button > 1) return false;
    for (int i = 0; i < q->n; i++) {
        const struct live_entry *e = &q->e[i];
        if (e->id != id) continue;
        if (!(e->flags & NOTIFY_F_ALARM) || !e->action[button][0]) return false;
        return live_take(q, id, out);
    }
    return false;
}

bool live_expire(struct live_queue *q, uint32_t now_ms, bool dnd)
{
    bool any = false;
    for (int i = q->n - 1; i >= 0; i--) {
        const struct live_entry *e = &q->e[i];
        if (e->flags & NOTIFY_F_STICKY) continue;
        if ((e->seen && (int32_t)(now_ms - e->until_ms) >= 0) || (dnd && !(e->flags & NOTIFY_F_ALARM))) { drop(q, i); any = true; }
    }
    return any;
}

int live_show(struct live_queue *q, uint32_t now_ms, bool dnd, struct live_entry out[NOTIFY_LIVE_VISIBLE])
{
    int n = 0;
    for (int i = 0; i < q->n && n < NOTIFY_LIVE_VISIBLE; i++) {
        struct live_entry *e = &q->e[i];
        if (dnd && !(e->flags & NOTIFY_F_ALARM)) continue;      /* waits until Do Not Disturb is off */
        if (!e->seen) { e->seen = true; e->until_ms = now_ms + NOTIFY_TOAST_MS; }
        out[n++] = *e;
    }
    return n;
}
