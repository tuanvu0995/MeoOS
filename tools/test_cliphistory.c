/* Host test for the clipboard history (gui/cliphistory.c built with CLIP_HOST_TEST). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cliphistory.h"
#include "clipboard.h"

static int fails, checks, dirty_frees;
void cliph_test_free(void *p, int len)
{
    for (int i = 0; i < len; i++) if (((unsigned char *)p)[i]) { dirty_frees++; break; }
    free(p);
}

#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

static bool add(const char *s) { return cliph_add(s, (int)strlen(s), 0); }

static bool is(int index, const char *s)
{
    struct cliph_item it;
    return cliph_get(index, &it) && it.len == (int)strlen(s) && !memcmp(it.data, s, (size_t)it.len);
}

static uint32_t id_at(int index)
{
    struct cliph_item it = { 0 };
    cliph_get(index, &it);
    return it.id;
}

int main(void)
{
    struct cliph_item it;
    char out[64];

    CHECK(cliph_count() == 0 && !cliph_get(0, &it) && !cliph_find(1, &it) && !cliph_remove(1));
    CHECK(add("one") && add("two") && add("three"));
    CHECK(cliph_count() == 3 && is(0, "three") && is(2, "one"));
    CHECK(add("one") && cliph_count() == 3 && is(0, "one") && is(1, "three"));      /* a repeat moves up */

    CHECK(!cliph_add("secret", 6, CLIP_SECRET));                                  /* never recorded */
    CHECK(!add("") && !add(" \n\t ") && !cliph_add(NULL, 3, 0) && !cliph_add("x", -1, 0));
    CHECK(cliph_count() == 3);

    uint32_t two = id_at(2);
    CHECK(cliph_set_pinned(two, true) && is(0, "two") && is(1, "one") && is(2, "three"));
    CHECK(cliph_find(two, &it) && it.pinned);
    CHECK(add("two") && cliph_count() == 3 && is(0, "two"));                        /* keeps its pin */
    CHECK(cliph_find(two, &it) && it.pinned);

    /* the item limit: the oldest unpinned entry goes, the pinned one stays */
    for (int i = 0; i < 40; i++) { char s[16]; snprintf(s, sizeof(s), "n%d", i); CHECK(add(s)); }
    CHECK(cliph_count() == CLIPH_MAX_ITEMS && is(0, "two") && is(1, "n39") && is(CLIPH_MAX_ITEMS - 1, "n16"));
    CHECK(!cliph_get(CLIPH_MAX_ITEMS, &it) && !cliph_get(-1, &it));

    int pinned = 1;
    for (int i = 1; i < cliph_count() && pinned < CLIPH_MAX_PINNED; i++) pinned += cliph_set_pinned(id_at(i), true);
    CHECK(pinned == CLIPH_MAX_PINNED && !cliph_set_pinned(id_at(CLIPH_MAX_PINNED), true));
    CHECK(cliph_set_pinned(two, false) && cliph_find(two, &it) && !it.pinned);

    cliph_clear();
    CHECK(cliph_count() == 0 && dirty_frees == 0);

    /* size limits */
    char *big = malloc(CLIPH_MAX_ITEM + 1);
    memset(big, 'a', CLIPH_MAX_ITEM + 1);
    CHECK(!cliph_add(big, CLIPH_MAX_ITEM + 1, 0) && cliph_count() == 0);
    for (int i = 0; i < 5; i++) { big[0] = (char)('A' + i); CHECK(cliph_add(big, CLIPH_MAX_ITEM, 0)); }
    CHECK(cliph_count() == CLIPH_MAX_BYTES / CLIPH_MAX_ITEM);                     /* the oldest made room */
    for (int i = 0; i < 4; i++) CHECK(cliph_set_pinned(id_at(i), true));
    CHECK(!add("no room") && cliph_count() == 4);                                  /* pins fill the budget */
    CHECK(cliph_remove(id_at(0)) && add("room again") && cliph_count() == 4);
    free(big);
    cliph_clear();
    CHECK(cliph_count() == 0 && dirty_frees == 0);

    /* previews */
    CHECK(cliph_preview("  \n  fn main() {\n}\n", 19, out, sizeof(out)) == 3 && !strcmp(out, "fn main() {"));
    CHECK(cliph_preview("a\tb\r\n", 5, out, sizeof(out)) == 1 && !strcmp(out, "a b"));
    CHECK(cliph_preview("abcdefgh", 8, out, 8) == 1 && !strcmp(out, "abcd..."));
    CHECK(cliph_preview("abcdefg", 7, out, 8) == 1 && !strcmp(out, "abcdefg"));
    const char *vi = "ti\xe1\xba\xbfng Vi\xe1\xbb\x87t";                          /* UTF-8 test data */
    CHECK(cliph_preview(vi, 14, out, 8) == 1 && !strcmp(out, "ti..."));            /* never half a character */
    CHECK(cliph_preview("", 0, out, sizeof(out)) == 0 && !out[0]);
    CHECK(cliph_preview("abc", 3, out, 2) == 1 && !out[0]);

    printf("cliphistory: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
