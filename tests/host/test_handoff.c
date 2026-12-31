/* Host test of gui/handoff_match.c: the types a sender may name and the lists an app declares. */
#include <stdio.h>
#include <string.h>
#include "handoff.h"
#include "handoff_match.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    CHECK(handoff_type_ok("text/calendar") && handoff_type_ok("application/vnd.ms-excel") && handoff_type_ok("image/svg+xml"));
    const char *bad[] = { "", "text", "/x", "text/", "a/b/c", "Text/plain", "text/*", "text/plain; charset=utf-8", "a /b" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(!handoff_type_ok(bad[i]));
    char longest[C3_HANDOFF_TYPE_MAX + 1];
    memset(longest, 'a', sizeof(longest));
    longest[1] = '/';
    longest[C3_HANDOFF_TYPE_MAX - 1] = 0;
    CHECK(handoff_type_ok(longest));
    longest[C3_HANDOFF_TYPE_MAX - 1] = 'a';
    longest[C3_HANDOFF_TYPE_MAX] = 0;
    CHECK(!handoff_type_ok(longest));

    const char *list = "add text/vcard, open image/*\nopen text/calendar\n";
    CHECK(handoff_accepts(list, C3_HANDOFF_ADD, "text/vcard"));
    CHECK(!handoff_accepts(list, C3_HANDOFF_OPEN, "text/vcard"));
    CHECK(handoff_accepts(list, C3_HANDOFF_OPEN, "image/png"));
    CHECK(!handoff_accepts(list, C3_HANDOFF_OPEN, "imagex/png"));
    CHECK(handoff_accepts(list, C3_HANDOFF_OPEN, "text/calendar"));
    CHECK(!handoff_accepts(list, C3_HANDOFF_OPEN, "text/calendars") && !handoff_accepts(list, C3_HANDOFF_OPEN, "text/calenda"));
    CHECK(!handoff_accepts(list, 3, "text/vcard") && !handoff_accepts(NULL, C3_HANDOFF_ADD, "text/vcard"));
    CHECK(!handoff_accepts("open */*", C3_HANDOFF_OPEN, "text/plain") && !handoff_accepts("", C3_HANDOFF_OPEN, "text/plain"));
    printf("handoff: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
