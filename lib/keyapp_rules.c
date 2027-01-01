/* keyapp_rules.c - what a request for a web password must look like (include/keyapp.h): pure functions, no
 * state, tested on the host by tests/host/keyapp_rules_test.c. The kernel checks this itself, whatever the app
 * says it checked, because the origin is what the user reads and what a saved password is matched by. */
#include "keyapp.h"
#include "string.h"
#include "utf8.h"

/* Bytes of s up to its NUL, or -1 when there is none within max */
static int field_len(const char *s, int max)
{
    for (int i = 0; i < max; i++)
        if (!s[i]) return i;
    return -1;
}

/* UTF-8 without control characters and without ones that do not show or change how the text around them reads */
static int plain_text(const char *s, int len)
{
    uint32_t c = 0;
    for (int i = 0; i < len;) {
        int k = utf8_decode(s + i, len - i, &c);
        if (k <= 0 || c < 0x20 || (c >= 0x7F && c <= 0xA0) || c == 0xAD || c == 0x61C || c == 0x180E ||
            (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF)
            return 0;
        i += k;
    }
    return 1;
}

/* The port after ':', without a leading zero, 1..65535 and not the scheme's own (which is left out) */
static int port_ok(const char *p, int usual)
{
    int n = 0, digits = 0;
    if (*p == '0') return 0;
    for (; *p; p++, digits++) {
        if (*p < '0' || *p > '9' || digits >= 5) return 0;
        n = n * 10 + (*p - '0');
    }
    return digits && n <= 65535 && n != usual;
}

/* "http://host[:port]" or "https://host[:port]": lower case, no user, path, query or fragment. A name is ASCII
 * (an international one in its punycode form); an IPv6 address stands in brackets. */
static int origin_ok(const char *o)
{
    int usual;
    if (!strncmp(o, "https://", 8)) { usual = 443; o += 8; }
    else if (!strncmp(o, "http://", 7)) { usual = 80; o += 7; }
    else return 0;
    if (*o == '[') {
        const char *end = o + 1;
        while ((*end >= '0' && *end <= '9') || (*end >= 'a' && *end <= 'f') || *end == ':' || *end == '.') end++;
        if (*end != ']' || end == o + 1) return 0;
        o = end + 1;
    } else {
        int n = 0, label = 0;
        for (; (*o >= 'a' && *o <= 'z') || (*o >= '0' && *o <= '9') || *o == '-' || *o == '.' || *o == '_'; o++, n++) {
            if (*o == '.' && !label) return 0;          /* no empty part: "a..b", ".a" */
            label = *o == '.' ? 0 : label + 1;
        }
        if (!n) return 0;
    }
    return !*o || (*o == ':' && port_ok(o + 1, usual));
}

int keyapp_ask_valid(const struct c3_keyapp_ask *a)
{
    int origin = field_len(a->origin, KEYAPP_ORIGIN_MAX);
    int account = field_len(a->account, KEYAPP_SECRET_MAX);
    int secret = field_len(a->secret, KEYAPP_SECRET_MAX);
    if (a->size != sizeof(*a) || (a->kind != KEYAPP_SAVE && a->kind != KEYAPP_FILL)) return 0;
    if (origin < 0 || account < 0 || secret < 0 || !origin_ok(a->origin) || !plain_text(a->account, account)) return 0;
    if (a->kind == KEYAPP_FILL) return secret == 0;
    return secret > 0 && plain_text(a->secret, secret);
}
