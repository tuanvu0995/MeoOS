/* The name of a new volume (lib/volname.c): what an erase takes before it writes. */
#include <string.h>
#include "test.h"
#include "volname.h"

int main(void)
{
    SECTION("usable names");
    CHECK(volume_name_ok("Untitled"));
    CHECK(volume_name_ok("a"));
    CHECK(volume_name_ok("My photos 2026"));
    CHECK(volume_name_ok("..."));
    CHECK(volume_name_ok(".hidden"));
    CHECK(volume_name_ok("\xc3\x9c \xe1\xbb\x95 \xf0\x9f\x93\xb7"));     /* two, three and four bytes */
    CHECK(volume_name_ok("1234567890123456789012345678901"));            /* 31 bytes */

    SECTION("length");
    CHECK(!volume_name_ok(""));
    CHECK(!volume_name_ok("12345678901234567890123456789012"));          /* 32 bytes */
    CHECK(!volume_name_ok("123456789012345678901234567890\xc3\x9c"));    /* 31 characters, 32 bytes */

    SECTION("characters");
    CHECK(!volume_name_ok("."));
    CHECK(!volume_name_ok(".."));
    CHECK(!volume_name_ok("a/b"));
    CHECK(!volume_name_ok("/"));
    CHECK(!volume_name_ok("a\nb"));
    CHECK(!volume_name_ok("\x01"));
    CHECK(!volume_name_ok("a\x7f"));
    CHECK(!volume_name_ok("a\xc2\x85"));                                 /* a C1 control */

    SECTION("bytes that are not UTF-8");
    CHECK(!volume_name_ok("a\x80"));                                     /* a stray continuation byte */
    CHECK(!volume_name_ok("a\xc3"));                                     /* cut off */
    CHECK(!volume_name_ok("\xc0\xaf"));                                  /* an overlong "/" */
    CHECK(!volume_name_ok("\xed\xa0\x80"));                              /* a surrogate */
    CHECK(!volume_name_ok("\xf4\x90\x80\x80"));                          /* above U+10FFFF */
    return test_end("volname");
}
