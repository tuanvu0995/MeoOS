/* Host test for the system clipboard (kernel/clipboard.c built with CLIP_HOST_TEST). Run by tools/test-input.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clipboard.h"

static int fails, checks;
/* kernel/clipboard.c hands every buffer it gives up to this hook: it must have been overwritten with zeros
 * first. `held` is the length of the item the test last stored, i.e. of the buffer being freed. */
extern uint32_t clip_test_now;
static int held, frees, dirty_frees;
void clip_test_free(void *p)
{
    frees++;
    for (int i = 0; i < held; i++) if (((unsigned char *)p)[i]) { dirty_frees++; break; }
    free(p);
}
static int put(const char *s, int n) { int r = clip_put(CLIP_TEXT, s, n); if (r == 0) held = n; return r; }
static int put_secret(const char *s, uint64_t owner, uint32_t ttl) { int n = (int)strlen(s), r = clip_put_owned(CLIP_TEXT, s, n, owner, ttl, CLIP_SECRET); if (r == 0) held = n; return r; }

#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void)
{
    char buf[64];
    CHECK(clip_size(CLIP_TEXT) == 0 && clip_read(CLIP_TEXT, buf, sizeof(buf)) == 0);
    uint32_t s0 = clip_serial();
    CHECK(clip_put(CLIP_TEXT, "hello", 5) == 0);
    CHECK(clip_serial() != s0 && clip_size(CLIP_TEXT) == 5);
    CHECK(clip_read(CLIP_TEXT, buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5));
    CHECK(clip_read(CLIP_TEXT, buf, 3) == 3 && !memcmp(buf, "hel", 3));              /* short buffer */
    CHECK(clip_read(CLIP_NONE, buf, sizeof(buf)) == 0 && clip_size(99) == 0);          /* other types: nothing */

    const char *vi = "ti\xe1\xba\xbfng Vi\xe1\xbb\x87t";                              /* "tiếng Việt", 14 bytes */
    CHECK(clip_put(CLIP_TEXT, vi, 14) == 0 && clip_size(CLIP_TEXT) == 14);
    CHECK(clip_read(CLIP_TEXT, buf, 4) == 2);                                          /* never half a character */
    CHECK(clip_read(CLIP_TEXT, buf, 5) == 5);

    CHECK(clip_put(CLIP_TEXT, "ab\xff" "cd", 5) == -1);                                /* not UTF-8: refused ... */
    CHECK(clip_put(CLIP_TEXT, "\xe1\xba", 2) == -1);                                   /* cut-off character */
    CHECK(clip_put(99, "x", 1) == -1 && clip_put(CLIP_TEXT, "x", -1) == -1);
    CHECK(clip_size(CLIP_TEXT) == 14);                                                 /* ... and the old item is kept */

    char *big = malloc(CLIP_MAX + 1);
    memset(big, 'a', CLIP_MAX + 1);
    CHECK(clip_put(CLIP_TEXT, big, CLIP_MAX + 1) == -1 && clip_size(CLIP_TEXT) == 14); /* too large: refused whole */
    CHECK(clip_put(CLIP_TEXT, big, CLIP_MAX) == 0 && clip_size(CLIP_TEXT) == CLIP_MAX);
    free(big);

    held = CLIP_MAX;                                                                   /* the 1 MB item is wiped when it goes */
    CHECK(clip_put(CLIP_TEXT, "", 0) == 0 && clip_size(CLIP_TEXT) == 0);               /* empty text = nothing */
    held = 0;
    CHECK(clip_put(CLIP_TEXT, "x", 1) == 0);
    clip_clear();
    CHECK(clip_size(CLIP_TEXT) == 0 && clip_read(CLIP_TEXT, buf, sizeof(buf)) == 0);
    /* ---- secrets: owner, time to live, wiping ---- */
    const uint64_t pm = 0x700000001ull, other = 0x900000002ull;     /* two app instances */
    char sbuf[64];
    int f0;

    /* expiry by the clock, without anybody clearing */
    clip_test_now = 1000;
    CHECK(put_secret("hunter2", pm, 30000) == 0 && clip_size(CLIP_TEXT) == 7 && clip_flags() == CLIP_SECRET);
    clip_test_now = 30999;
    CHECK(clip_read(CLIP_TEXT, sbuf, sizeof(sbuf)) == 7 && !memcmp(sbuf, "hunter2", 7));     /* 1 ms before the deadline */
    uint32_t ser = clip_serial();
    f0 = frees;
    clip_test_now = 31000;
    CHECK(clip_size(CLIP_TEXT) == 0 && clip_read(CLIP_TEXT, sbuf, sizeof(sbuf)) == 0);      /* a read never hands out an expired item */
    CHECK(frees == f0 + 1 && clip_serial() != ser && clip_flags() == 0);
    held = 0;

    /* the timer path: clip_expire() wipes with no reader involved; before the time it does nothing */
    clip_test_now = 50000;
    CHECK(put_secret("s3cret", pm, 1000) == 0);
    f0 = frees;
    clip_test_now = 50999; clip_expire(); CHECK(frees == f0);
    clip_test_now = 51000; clip_expire(); CHECK(frees == f0 + 1);
    held = 0;
    CHECK(clip_size(CLIP_TEXT) == 0);

    /* the millisecond clock wraps: the deadline still holds */
    clip_test_now = 0xFFFFFF00u;
    CHECK(put_secret("wrap", pm, 1000) == 0);
    clip_test_now = 0xFFFFFFFFu; CHECK(clip_size(CLIP_TEXT) == 4);
    clip_test_now = 0x000002E7u; CHECK(clip_size(CLIP_TEXT) == 4);  /* 999 ms after the put */
    clip_test_now = 0x000002E8u; CHECK(clip_size(CLIP_TEXT) == 0);
    held = 0;

    /* no time to live = stays; too long a time is refused and the old item is kept */
    clip_test_now = 100;
    CHECK(put_secret("keep", pm, 0) == 0);
    clip_test_now = 0x7FFFFFFFu; CHECK(clip_size(CLIP_TEXT) == 4);
    CHECK(clip_put_owned(CLIP_TEXT, "x", 1, pm, CLIP_TTL_MAX_MS + 1, CLIP_SECRET) == -1 && clip_size(CLIP_TEXT) == 4);
    CHECK(put_secret("tenmin", pm, CLIP_TTL_MAX_MS) == 0);
    clip_test_now += CLIP_TTL_MAX_MS - 1; CHECK(clip_size(CLIP_TEXT) == 6);
    clip_test_now += 1; CHECK(clip_size(CLIP_TEXT) == 0);
    held = 0;

    /* clear_owned: only the owner, only its secret, only while it is still the item */
    clip_test_now = 100;
    CHECK(put_secret("pw-one", pm, 30000) == 0);
    CHECK(!clip_clear_owned(other) && !clip_clear_owned(0) && clip_size(CLIP_TEXT) == 6);   /* not the owner */
    f0 = frees;
    CHECK(clip_clear_owned(pm) && clip_size(CLIP_TEXT) == 0 && frees == f0 + 1);            /* the owner, unfocused or not */
    held = 0;
    CHECK(!clip_clear_owned(pm));                                                           /* nothing left to clear */

    CHECK(put_secret("pw-two", pm, 30000) == 0);
    CHECK(put("user text", 9) == 0);                                                        /* the user copied something else since */
    CHECK(!clip_clear_owned(pm) && clip_size(CLIP_TEXT) == 9 && clip_flags() == 0);
    clip_test_now += 60000;
    CHECK(clip_size(CLIP_TEXT) == 9);                                                       /* and the old deadline does not hit the new item */

    CHECK(put_secret("pw-three", pm, 30000) == 0);
    CHECK(clip_put_owned(CLIP_TEXT, "plain", 5, pm, 0, 0) == 0); held = 5;                  /* the same app copied ordinary text */
    CHECK(!clip_clear_owned(pm) && clip_size(CLIP_TEXT) == 5);
    CHECK(put_secret("theirs", other, 0) == 0);
    CHECK(!clip_clear_owned(pm) && clip_clear_owned(other));
    held = 0;

    /* expired first, then clear_owned: false, and no double free */
    CHECK(put_secret("late", pm, 10) == 0);
    clip_test_now += 10;
    f0 = frees;
    CHECK(!clip_clear_owned(pm) && frees == f0 + 1);
    held = 0;

    /* lock / log out: every secret goes, ordinary text stays */
    CHECK(put_secret("lockme", pm, 0) == 0);
    clip_wipe_secret(); held = 0;
    CHECK(clip_size(CLIP_TEXT) == 0);
    CHECK(put("stays", 5) == 0);
    clip_wipe_secret();
    CHECK(clip_size(CLIP_TEXT) == 5);

    /* every buffer given up so far (replace, clear, expiry, the 1 MB item above) was zero when freed */
    clip_clear(); held = 0;
    CHECK(frees > 10 && dirty_frees == 0);

    printf("clipboard: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
