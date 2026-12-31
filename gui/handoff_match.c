#include "handoff_match.h"
#include "handoff.h"
#include <string.h>

static bool type_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-'; }

bool handoff_type_ok(const char *type)
{
    int slashes = 0, i = 0;
    for (; type[i]; i++) {
        if (i >= C3_HANDOFF_TYPE_MAX - 1) return false;
        if (type[i] == '/') {
            if (!i || !type[i + 1]) return false;
            slashes++;
        } else if (!type_char(type[i])) return false;
    }
    return slashes == 1;
}

bool handoff_accepts(const char *list, uint32_t verb, const char *type)
{
    const char *word = verb == C3_HANDOFF_OPEN ? "open " : verb == C3_HANDOFF_ADD ? "add " : NULL;
    if (!list || !word || !handoff_type_ok(type)) return false;
    size_t wlen = strlen(word), major = (size_t)(strchr(type, '/') - type) + 1;
    while (*list) {
        while (*list == ' ' || *list == ',' || *list == '\n') list++;
        const char *end = list;
        while (*end && *end != ',' && *end != '\n') end++;
        size_t n = (size_t)(end - list);
        while (n && list[n - 1] == ' ') n--;
        if (n > wlen && !strncmp(list, word, wlen)) {
            const char *t = list + wlen;
            size_t tn = n - wlen;
            if (tn == strlen(type) && !strncmp(t, type, tn)) return true;
            if (tn == major + 1 && t[major] == '*' && !strncmp(t, type, major)) return true;
        }
        list = end;
    }
    return false;
}
