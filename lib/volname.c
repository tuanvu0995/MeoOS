/* The rule for the name of a new volume (include/volname.h). */
#include "volname.h"
#include "utf8.h"
#include <string.h>

bool volume_name_ok(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > VOLNAME_MAX || !strcmp(s, ".") || !strcmp(s, "..")) return false;
    for (size_t at = 0; at < n;) {
        uint32_t c;
        int len = utf8_decode(s + at, (int)(n - at), &c);
        if (len <= 0 || c == '/' || c < 0x20 || (c >= 0x7f && c < 0xa0)) return false;
        at += (size_t)len;
    }
    return true;
}
