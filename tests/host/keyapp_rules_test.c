/* Host test of lib/keyapp_rules.c: which requests for a web password are acceptable. */
#include <stdio.h>
#include <string.h>
#include "keyapp.h"
#include "test.h"

static int ask(uint32_t kind, const char *origin, const char *account, const char *secret)
{
    struct c3_keyapp_ask a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.kind = kind;
    snprintf(a.origin, sizeof(a.origin), "%s", origin);
    snprintf(a.account, sizeof(a.account), "%s", account);
    snprintf(a.secret, sizeof(a.secret), "%s", secret);
    return keyapp_ask_valid(&a);
}

static int origin(const char *o) { return ask(KEYAPP_FILL, o, "", ""); }

int main(void)
{
    CHECK(origin("https://shop.example"));
    CHECK(origin("http://shop.example"));
    CHECK(origin("https://shop.example:8443"));
    CHECK(origin("https://xn--nxasmq6b.example"));
    CHECK(origin("https://[2001:db8::1]:8443"));
    CHECK(origin("http://localhost:3000"));

    CHECK(!origin("shop.example"));
    CHECK(!origin("ftp://shop.example"));
    CHECK(!origin("HTTPS://shop.example"));
    CHECK(!origin("https://Shop.example"));
    CHECK(!origin("https://shop.example/"));
    CHECK(!origin("https://shop.example/login"));
    CHECK(!origin("https://shop.example?x=1"));
    CHECK(!origin("https://shop.example#x"));
    CHECK(!origin("https://user@shop.example"));
    CHECK(!origin("https://shop.example@evil.example"));
    CHECK(!origin("https://shop..example"));
    CHECK(!origin("https://.example"));
    CHECK(!origin("https://"));
    CHECK(!origin("https://shop.example:443"));         /* the scheme's own port is left out */
    CHECK(!origin("http://shop.example:80"));
    CHECK(!origin("https://shop.example:"));
    CHECK(!origin("https://shop.example:0443"));
    CHECK(!origin("https://shop.example:65536"));
    CHECK(!origin("https://[]"));
    CHECK(!origin("https://sh\xc3\xb6p.example"));      /* a name outside ASCII comes as punycode */

    CHECK(ask(KEYAPP_SAVE, "https://shop.example", "sam", "pw"));
    CHECK(ask(KEYAPP_SAVE, "https://shop.example", "", "p w"));
    CHECK(ask(KEYAPP_FILL, "https://shop.example", "sam", ""));
    CHECK(!ask(KEYAPP_SAVE, "https://shop.example", "sam", ""));
    CHECK(!ask(KEYAPP_FILL, "https://shop.example", "sam", "pw"));
    CHECK(!ask(3, "https://shop.example", "sam", "pw"));
    CHECK(!ask(KEYAPP_SAVE, "https://shop.example", "a\nb", "pw"));
    CHECK(!ask(KEYAPP_SAVE, "https://shop.example", "a\xe2\x80\xae" "b", "pw"));    /* right-to-left override */
    CHECK(!ask(KEYAPP_SAVE, "https://shop.example", "sam", "p\tw"));
    CHECK(!ask(KEYAPP_SAVE, "https://shop.example", "sam", "\xff"));

    struct c3_keyapp_ask a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a) - 1;
    a.kind = KEYAPP_FILL;
    strcpy(a.origin, "https://shop.example");
    CHECK(!keyapp_ask_valid(&a));
    a.size = sizeof(a);
    CHECK(keyapp_ask_valid(&a));
    memset(a.account, 'a', sizeof(a.account));          /* no end */
    CHECK(!keyapp_ask_valid(&a));
    return test_end("keyapp_rules_test");
}
