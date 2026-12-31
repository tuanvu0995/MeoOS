/* The clipboard history (include/cliphistory.h). With CLIP_HOST_TEST the file builds on the host with
 * malloc (tools/test_cliphistory.c). */
#include "cliphistory.h"
#include "clipboard.h"

#ifdef CLIP_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define cliph_alloc(n) malloc(n)
void cliph_test_free(void *p, int len);     /* the test looks at the buffer, then frees it */
#define cliph_free(p, len) cliph_test_free(p, len)
#else
#include "c3os.h"
#define cliph_alloc(n) kmalloc_owner(n, OWNER_KERNEL)
#define cliph_free(p, len) kfree(p)
#endif

struct entry {
    uint8_t *data;
    int len;
    uint32_t id;
    bool pinned;
};

static struct entry entries[CLIPH_MAX_ITEMS];  /* newest first; [0, count) are in use */
static int count, total_bytes, pinned_count, pinned_bytes;
static uint32_t last_id;

/* Overwrite with zeros in a way the compiler cannot drop before the free that follows. */
static void wipe(uint8_t *p, int n)
{
    volatile uint8_t *v = p;
    while (n-- > 0) *v++ = 0;
}

static int index_of(uint32_t id)
{
    for (int i = 0; i < count; i++) if (entries[i].id == id) return i;
    return -1;
}

static void drop(int i)
{
    struct entry e = entries[i];
    total_bytes -= e.len;
    if (e.pinned) { pinned_count--; pinned_bytes -= e.len; }
    count--;
    memmove(&entries[i], &entries[i + 1], (size_t)(count - i) * sizeof(entries[0]));
    memset(&entries[count], 0, sizeof(entries[0]));
    wipe(e.data, e.len);
    cliph_free(e.data, e.len);
}

static void move_to_top(int i)
{
    struct entry e = entries[i];
    memmove(&entries[1], &entries[0], (size_t)i * sizeof(entries[0]));
    entries[0] = e;
}

static bool blank(const uint8_t *s, int n)
{
    for (int i = 0; i < n; i++) if (s[i] > ' ') return false;
    return true;
}

/* Remove the oldest entries that are not pinned until one more of `len` bytes fits. */
static void make_room(int len)
{
    for (int i = count - 1; i >= 0 && (count >= CLIPH_MAX_ITEMS || total_bytes + len > CLIPH_MAX_BYTES); i--)
        if (!entries[i].pinned) drop(i);
}

bool cliph_add(const void *data, int len, unsigned flags)
{
    if ((flags & CLIP_SECRET) || !data || len <= 0 || len > CLIPH_MAX_ITEM || blank(data, len)) return false;
    for (int i = 0; i < count; i++)
        if (entries[i].len == len && !memcmp(entries[i].data, data, (size_t)len)) { move_to_top(i); return true; }
    /* Checked before anything is evicted: a copy that cannot be kept must not cost older entries. */
    if (pinned_count >= CLIPH_MAX_ITEMS || pinned_bytes + len > CLIPH_MAX_BYTES) return false;
    uint8_t *copy = cliph_alloc((size_t)len);
    if (!copy) return false;
    memcpy(copy, data, (size_t)len);
    make_room(len);
    memmove(&entries[1], &entries[0], (size_t)count * sizeof(entries[0]));
    if (++last_id == 0) last_id = 1;
    entries[0] = (struct entry){ .data = copy, .len = len, .id = last_id };
    count++;
    total_bytes += len;
    return true;
}

int cliph_count(void) { return count; }

static void fill(const struct entry *e, struct cliph_item *out)
{
    *out = (struct cliph_item){ .id = e->id, .data = e->data, .len = e->len, .pinned = e->pinned };
}

bool cliph_get(int index, struct cliph_item *out)
{
    if (index < 0 || index >= count) return false;
    bool want_pinned = index < pinned_count;
    int skip = want_pinned ? index : index - pinned_count;
    for (int i = 0; i < count; i++) {
        if (entries[i].pinned != want_pinned) continue;
        if (skip-- == 0) { fill(&entries[i], out); return true; }
    }
    return false;
}

bool cliph_find(uint32_t id, struct cliph_item *out)
{
    int i = index_of(id);
    if (i < 0) return false;
    fill(&entries[i], out);
    return true;
}

bool cliph_set_pinned(uint32_t id, bool pinned)
{
    int i = index_of(id);
    if (i < 0) return false;
    struct entry *e = &entries[i];
    if (e->pinned == pinned) return true;
    if (pinned && pinned_count >= CLIPH_MAX_PINNED) return false;
    e->pinned = pinned;
    pinned_count += pinned ? 1 : -1;
    pinned_bytes += pinned ? e->len : -e->len;
    return true;
}

bool cliph_remove(uint32_t id)
{
    int i = index_of(id);
    if (i < 0) return false;
    drop(i);
    return true;
}

void cliph_clear(void)
{
    while (count) drop(count - 1);
}

/* Bytes of the UTF-8 character that starts with `c` (the clipboard only holds valid UTF-8). */
static int char_len(uint8_t c) { return c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4; }

int cliph_preview(const void *data, int len, char *out, size_t max)
{
    const uint8_t *s = data;
    int lines = len > 0 ? 1 : 0;
    for (int i = 0; i + 1 < len; i++) if (s[i] == '\n') lines++;   /* a final newline opens no line */
    if (max < 4) { if (max) out[0] = 0; return lines; }

    int i = 0;
    while (i < len && s[i] <= ' ') i++;
    int end = i;
    while (end < len && s[end] != '\n' && s[end] != '\r') end++;
    bool cut = (size_t)(end - i) > max - 1;
    size_t limit = cut ? max - 4 : max - 1, n = 0;
    while (i < end) {
        int k = char_len(s[i]);
        if (k > end - i || n + (size_t)k > limit) break;
        if (s[i] < ' ' || s[i] == 0x7F) out[n] = ' ';
        else memcpy(out + n, s + i, (size_t)k);
        n += (size_t)k;
        i += k;
    }
    if (cut) { memcpy(out + n, "...", 3); n += 3; }
    out[n] = 0;
    return lines;
}
