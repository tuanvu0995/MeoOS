#include "showfile.h"
#include <string.h>

static bool put(char *line, size_t max, size_t *n, const char *s, size_t len)
{
    if (len >= max - *n) return false;              /* room for the text and the final 0 */
    memcpy(line + *n, s, len);
    *n += len;
    return true;
}

bool show_files_line(const char *path, char *line, size_t max)
{
    size_t n = 0;
    if (!max || path[0] != '/') return false;
    bool ok = put(line, max, &n, "explorer '", 10);
    for (const char *c = path; ok && *c; c++)
        ok = *c == '\'' ? put(line, max, &n, "'\\''", 4) : put(line, max, &n, c, 1);
    ok = ok && put(line, max, &n, "'", 1);
    line[ok ? n : 0] = 0;
    return ok;
}
