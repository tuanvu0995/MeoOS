/* Host test of the kernel's formatter (lib/printf.c): the precision of %s, with which a name that ends in no zero,
 * such as a Wi-Fi network's, is printed. */
#include <string.h>
#include "kernel.h"
#include "test.h"

int main(void)
{
    char out[64];
    const char name[4] = { 'h', 'o', 'm', 'e' };        /* no zero after it */

    SECTION("precision from an argument");
    ksnprintf(out, sizeof(out), "[%.*s] %d", 4, name, 7);
    CHECK(!strcmp(out, "[home] 7"));
    ksnprintf(out, sizeof(out), "[%.*s]", 0, name);
    CHECK(!strcmp(out, "[]"));

    SECTION("precision in the format, with a width, and none");
    ksnprintf(out, sizeof(out), "[%.2s][%-4.2s][%4.2s]", "abc", "abc", "abc");
    CHECK(!strcmp(out, "[ab][ab  ][  ab]"));
    ksnprintf(out, sizeof(out), "[%.9s][%s][%.*s]", "ab", "cd", -1, "ef");
    CHECK(!strcmp(out, "[ab][cd][ef]"));
    return test_end("printf_test");
}
