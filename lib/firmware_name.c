/* Which names a firmware file may have (include/firmware.h). No kernel state: tests/host/firmware_name_test.c runs
 * it on the development computer. */
#include "firmware.h"
#include <string.h>

#define PARTS_MAX 3

static bool name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == ',' || c == '+' || c == '-';
}

bool firmware_name_ok(const char *name)
{
    size_t n = 0;
    unsigned parts = 1;
    for (; name[n]; n++) {
        if (n + 1 >= FIRMWARE_NAME_MAX) return false;
        bool start = !n || name[n - 1] == '/';
        if (name[n] == '/') {
            if (start || ++parts > PARTS_MAX) return false;
        } else if (!name_char(name[n]) || (start && name[n] == '.')) {
            return false;
        }
    }
    if (!n || name[n - 1] == '/') return false;
    return n < 4 || strcmp(name + n - 4, ".new");       /* the name of a file that is still being written */
}
