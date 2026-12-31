/* The system clipboard (include/clipboard.h). The storage and its lock come from the kernel; with
 * CLIP_HOST_TEST the file builds on the host with malloc (tools/test_clipboard.c). */
#include "clipboard.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef CLIP_HOST_TEST
#include <stdlib.h>
#include <string.h>
#define clip_alloc(n) malloc(n)
void clip_test_free(void *p);           /* the test looks at the buffer, then frees it */
uint32_t clip_test_now;                 /* the test's clock, in milliseconds */
#define clip_free(p)  clip_test_free(p)
#define clip_now()    clip_test_now
#define LOCK()
#define UNLOCK()
#else
#include "c3os.h"
static struct rmutex clip_lock = RMUTEX_INIT;
#define clip_alloc(n) kmalloc_owner(n, OWNER_KERNEL)
#define clip_free(p)  kfree(p)
#define clip_now()    millis()
#define LOCK()   rmutex_lock(&clip_lock)
#define UNLOCK() rmutex_unlock(&clip_lock)
#endif

static uint8_t *item;
static int item_len, item_type;
static uint64_t item_owner;             /* who put it (0 = nobody) */
static unsigned item_flags;
static bool item_expires;
static uint32_t item_deadline;          /* clip_now() value at which it is removed, if item_expires */
static uint32_t serial;

/* Overwrite with zeros in a way the compiler cannot drop as "dead" before the free that follows. */
static void wipe(uint8_t *p, int n)
{
    volatile uint8_t *v = p;
    while (n-- > 0) *v++ = 0;
}

/* Take the item out (lock held). The caller wipes and frees what is returned, outside the lock. */
static uint8_t *detach(int *len)
{
    uint8_t *old = item;
    *len = item_len;
    item = NULL; item_len = 0; item_type = CLIP_NONE;
    item_owner = 0; item_flags = 0; item_expires = false;
    return old;
}

static void discard(uint8_t *old, int len)
{
    if (!old) return;
    wipe(old, len);
    clip_free(old);
}

/* Lock held: is the item's time up? The subtraction is safe across a wrap of the millisecond clock. */
static bool expired(void) { return item && item_expires && (int32_t)(clip_now() - item_deadline) >= 0; }

void clip_expire(void)
{
    int len = 0;
    LOCK();
    uint8_t *old = NULL;
    if (expired()) { old = detach(&len); serial++; }
    UNLOCK();
    discard(old, len);
}

/* Length of the longest prefix of s[0..n) that is whole, well-formed UTF-8 characters. */
static int utf8_prefix(const uint8_t *s, int n)
{
    int i = 0;
    while (i < n) {
        uint8_t c = s[i];
        int k = c < 0x80 ? 1 : (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (!k || i + k > n) break;
        bool ok = true;
        for (int j = 1; j < k; j++) if ((s[i + j] & 0xC0) != 0x80) ok = false;
        if (!ok) break;
        i += k;
    }
    return i;
}

int clip_put(int type, const void *data, int len) { return clip_put_owned(type, data, len, 0, 0, 0); }

int clip_put_owned(int type, const void *data, int len, uint64_t owner, uint32_t ttl_ms, unsigned flags)
{
    if (type != CLIP_TEXT || len < 0 || len > CLIP_MAX || (len && !data) || ttl_ms > CLIP_TTL_MAX_MS) return -1;
    if (utf8_prefix(data, len) != len) return -1;
    uint8_t *copy = NULL;
    if (len) {
        copy = clip_alloc((size_t)len);
        if (!copy) return -1;
        memcpy(copy, data, (size_t)len);
    }
    int old_len = 0;
    LOCK();
    uint8_t *old = detach(&old_len);
    item = copy; item_len = len; item_type = len ? type : CLIP_NONE;
    if (len) {
        item_owner = owner;
        item_flags = flags;
        item_expires = ttl_ms != 0;
        item_deadline = clip_now() + ttl_ms;
    }
    serial++;
    UNLOCK();
    discard(old, old_len);
    return 0;
}

int clip_size(int type)
{
    clip_expire();
    LOCK();
    int n = item_type == type ? item_len : 0;
    UNLOCK();
    return n;
}

int clip_read(int type, void *out, int max)
{
    int n = 0;
    clip_expire();
    LOCK();
    if (item_type == type && out && max > 0) {
        n = item_len < max ? item_len : max;
        if (n < item_len && type == CLIP_TEXT) n = utf8_prefix(item, n);    /* never half a character */
        memcpy(out, item, (size_t)n);
    }
    UNLOCK();
    return n;
}

void clip_clear(void)
{
    int len = 0;
    LOCK();
    uint8_t *old = detach(&len);
    serial++;
    UNLOCK();
    discard(old, len);
}

bool clip_clear_owned(uint64_t owner)
{
    int len = 0;
    uint8_t *old = NULL;
    clip_expire();
    LOCK();
    if (owner && item && item_owner == owner && (item_flags & CLIP_SECRET)) { old = detach(&len); serial++; }
    UNLOCK();
    discard(old, len);
    return old != NULL;
}

void clip_wipe_secret(void)
{
    int len = 0;
    uint8_t *old = NULL;
    LOCK();
    if (item && (item_flags & CLIP_SECRET)) { old = detach(&len); serial++; }
    UNLOCK();
    discard(old, len);
}

unsigned clip_flags(void)
{
    clip_expire();
    LOCK();
    unsigned f = item ? item_flags : 0;
    UNLOCK();
    return f;
}

uint32_t clip_serial(void) { return serial; }
