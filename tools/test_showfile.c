/* Host test of gui/showfile.c (tools/test-input.sh): a path stays one quoted word. */
#include "../gui/showfile.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    char line[64];
    assert(show_files_line("/root/a.txt", line, sizeof(line)) && !strcmp(line, "explorer '/root/a.txt'"));
    assert(show_files_line("/t/-x y;reboot $(z) `w`", line, sizeof(line)) &&
           !strcmp(line, "explorer '/t/-x y;reboot $(z) `w`'"));
    assert(show_files_line("/t/a'b", line, sizeof(line)) && !strcmp(line, "explorer '/t/a'\\''b'"));
    assert(!show_files_line("relative", line, sizeof(line)));
    assert(!show_files_line("-e", line, sizeof(line)));
    assert(!show_files_line("", line, sizeof(line)));
    /* exactly full, and one byte short: refused, never cut */
    assert(show_files_line("/ab", line, 15) && strlen(line) == 14);
    assert(!show_files_line("/ab", line, 14) && !line[0]);
    assert(!show_files_line("/a'", line, 16) && !line[0]);
    puts("showfile: ok");
    return 0;
}
