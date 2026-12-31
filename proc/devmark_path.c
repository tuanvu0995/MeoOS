/* The rules of the developer mark that need nothing but the text they are given (include/devmark.h). */
#include <string.h>
#include "devmark.h"

static bool below(const char *abs, const char *folder, size_t n)
{
    return !strncmp(abs, folder, n) && abs[n] == '/';
}

bool devmark_under_system(const char *abs)
{
    return !strcmp(abs, "/system") || below(abs, "/system", 7);
}

int devmark_place(const char *abs, const char *home)
{
    if (below(abs, "/usr", 4) || below(abs, "/opt", 4)) return DEV_PLACE_ROOT;
    size_t n = strlen(home);
    if (n > 1 && below(abs, home, n) && below(abs + n, "/Developer", 10)) return DEV_PLACE_HOME;
    return DEV_PLACE_NONE;
}

static bool blank(char c) { return c == ' ' || c == '\t'; }

int shebang_parse(const char *head, size_t len, char interp[SHEBANG_MAX], char arg[SHEBANG_MAX])
{
    interp[0] = arg[0] = 0;
    if (len < 2 || head[0] != '#' || head[1] != '!') return 1;
    size_t end = 2;
    if (len > SHEBANG_MAX) len = SHEBANG_MAX;
    while (end < len && head[end] != '\n') {
        if (!head[end]) return -1;
        end++;
    }
    if (end == SHEBANG_MAX) return -1;          /* cut: what was read is not the whole line */
    while (end > 2 && (blank(head[end - 1]) || head[end - 1] == '\r')) end--;
    size_t at = 2;
    while (at < end && blank(head[at])) at++;
    size_t from = at;
    while (at < end && !blank(head[at])) at++;
    if (from == at || head[from] != '/') return -1;
    memcpy(interp, head + from, at - from);
    interp[at - from] = 0;
    while (at < end && blank(head[at])) at++;
    memcpy(arg, head + at, end - at);
    arg[end - at] = 0;
    return 0;
}
