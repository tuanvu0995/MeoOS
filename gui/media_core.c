/* What plays: the table and its rules (gui/media_core.h). No kernel calls, so the rules are tested on the host. */
#include "media_core.h"

/* Bytes of the UTF-8 character that starts at p, of at most `left`; 0 when it is not one. */
static int utf8_len(const unsigned char *p, int left)
{
    unsigned char c = p[0];
    int n = c < 0x80 ? 1 : (c >= 0xC2 && c <= 0xDF) ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
    if (!n || n > left) return 0;
    for (int i = 1; i < n; i++)
        if ((p[i] & 0xC0) != 0x80) return 0;
    if (c == 0xE0 && p[1] < 0xA0) return 0;             /* longer than needed */
    if (c == 0xED && p[1] > 0x9F) return 0;             /* a surrogate */
    if (c == 0xF0 && p[1] < 0x90) return 0;
    if (c == 0xF4 && p[1] > 0x8F) return 0;             /* above U+10FFFF */
    return n;
}

/* A field of `size` bytes: ends it, keeps whole characters, puts a space for a control character and '?' for a
 * byte that is no character. */
static void sanitize_text(char *text, int size)
{
    unsigned char *p = (unsigned char *)text;
    int in = 0, out = 0;
    while (in < size && p[in]) {
        int n = utf8_len(p + in, size - in);
        if (!n) {
            /* a character cut off by the end of the field goes; anything else broken is shown as '?' */
            if (in + 4 > size && (p[in] & 0xC0) == 0xC0) break;
            if (out + 1 >= size) break;
            p[out++] = '?';
            in++;
            continue;
        }
        bool control = (n == 1 && (p[in] < 0x20 || p[in] == 0x7F)) || (n == 2 && p[in] == 0xC2 && p[in + 1] < 0xA0);
        if (control) {
            if (out + 1 >= size) break;
            p[out++] = ' ';
            in += n;
            continue;
        }
        if (out + n >= size) break;                     /* room for the terminating 0 */
        for (int i = 0; i < n; i++) p[out++] = p[in++];
    }
    for (; out < size; out++) p[out] = 0;
}

void media_core_sanitize(struct media_info *info)
{
    sanitize_text(info->title, MEDIA_TITLE_MAX);
    sanitize_text(info->artist, MEDIA_ARTIST_MAX);
    info->has_cover = info->has_cover != 0;
    info->reserved = 0;
    for (int i = 0; i < MEDIA_COVER * MEDIA_COVER; i++)
        info->cover[i] = info->has_cover ? info->cover[i] & 0x00FFFFFFu : 0;
}

static struct media_entry *find(struct media_table *t, int pid, uint32_t serial)
{
    for (int i = 0; i < MEDIA_ENTRIES; i++)
        if (t->entry[i].used && t->entry[i].pid == pid && t->entry[i].serial == serial) return &t->entry[i];
    return 0;
}

/* A free entry; else the paused one that began longest ago, else the one that did. */
static struct media_entry *room(struct media_table *t, media_alive_fn alive)
{
    struct media_entry *paused = 0, *oldest = 0;
    for (int i = 0; i < MEDIA_ENTRIES; i++) {
        struct media_entry *e = &t->entry[i];
        if (!e->used || !alive(e->pid, e->serial)) return e;
        if (e->info.state == MEDIA_PAUSED && (!paused || e->started < paused->started)) paused = e;
        if (!oldest || e->started < oldest->started) oldest = e;
    }
    return paused ? paused : oldest;
}

int media_core_publish(struct media_table *t, int pid, uint32_t serial, int uid, struct media_info *info,
                       uint64_t now_ms, media_alive_fn alive)
{
    if (info->size != sizeof(*info) || info->state > MEDIA_PAUSED || (info->buttons & ~MEDIA_ALL_BUTTONS))
        return MEDIA_BAD;
    struct media_entry *e = find(t, pid, serial);
    if (info->state == MEDIA_NONE) {
        if (e) { e->used = false; t->version++; }
        return MEDIA_ENTRIES;
    }
    media_core_sanitize(info);
    bool fresh = !e;
    if (fresh) {
        e = room(t, alive);
        e->used = true;
        e->pid = pid;
        e->serial = serial;
        e->second_ms = now_ms;
        e->publishes = 0;
        e->head = e->count = 0;
    }
    if (now_ms - e->second_ms >= 1000) { e->second_ms = now_ms; e->publishes = 0; }
    if (e->publishes >= MEDIA_RATE) return MEDIA_BUSY;
    e->publishes++;
    if (info->state == MEDIA_PLAYING && (fresh || e->info.state != MEDIA_PLAYING)) e->started = ++t->started;
    else if (fresh) e->started = 0;             /* never played: behind every one that has */
    e->uid = uid;
    e->info = *info;
    t->version++;
    return (int)(e - t->entry);
}

bool media_core_reap(struct media_table *t, int signed_in_uid, media_alive_fn alive)
{
    bool gone = false;
    for (int i = 0; i < MEDIA_ENTRIES; i++) {
        struct media_entry *e = &t->entry[i];
        if (e->used && (!alive(e->pid, e->serial) || signed_in_uid < 0)) {
            e->used = false;
            e->count = 0;
            t->version++;
            gone = true;
        }
    }
    return gone;
}

int media_core_current(const struct media_table *t, int uid, media_alive_fn alive)
{
    int best = -1;
    for (int i = 0; i < MEDIA_ENTRIES; i++) {
        const struct media_entry *e = &t->entry[i];
        if (e->used && e->uid == uid && alive(e->pid, e->serial)
            && (best < 0 || e->started > t->entry[best].started)) best = i;
    }
    return best;
}

bool media_core_command(struct media_table *t, int index, uint32_t button)
{
    if (index < 0 || index >= MEDIA_ENTRIES) return false;
    struct media_entry *e = &t->entry[index];
    bool one = button == MEDIA_PREVIOUS || button == MEDIA_PLAY_PAUSE || button == MEDIA_NEXT;
    if (!e->used || !one || !(e->info.buttons & button) || e->count == MEDIA_QUEUE) return false;
    e->queue[(e->head + e->count) % MEDIA_QUEUE] = (uint8_t)button;
    e->count++;
    return true;
}

int media_core_take(struct media_table *t, int pid, uint32_t serial)
{
    struct media_entry *e = find(t, pid, serial);
    if (!e) return -1;
    if (!e->count) return 0;
    int button = e->queue[e->head];
    e->head = (uint8_t)((e->head + 1) % MEDIA_QUEUE);
    e->count--;
    return button;
}
