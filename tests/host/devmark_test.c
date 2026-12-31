/* The rules of the developer mark that need only text (proc/devmark_path.c): places and "#!" lines */
#include <string.h>
#include "devmark.h"
#include "test.h"

#define HOME "/home/ann"
static int parse(const char *s, char *interp, char *arg) { return shebang_parse(s, strlen(s), interp, arg); }

int main(void)
{
    SECTION("places");
    CHECK(devmark_place("/usr/bin/cc", HOME) == DEV_PLACE_ROOT && devmark_place("/opt/x/y", "") == DEV_PLACE_ROOT);
    CHECK(devmark_place("/home/ann/Developer/t/target/a", HOME) == DEV_PLACE_HOME);
    CHECK(devmark_place("/home/ann/Developer", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_place("/home/ann/Developers/a", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_place("/home/bob/Developer/a", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_place("/home/annie/Developer/a", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_place("/Developer/a", "/") == DEV_PLACE_NONE && devmark_place("/Developer/a", "") == DEV_PLACE_NONE);
    CHECK(devmark_place("/usrx/a", HOME) == DEV_PLACE_NONE && devmark_place("/usr", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_place("/data/apps/x/app.elf", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_place("/tmp/a", HOME) == DEV_PLACE_NONE);
    CHECK(devmark_under_system("/system") && devmark_under_system("/system/apps/ls"));
    CHECK(!devmark_under_system("/systemx") && !devmark_under_system("/usr/system/a"));

    SECTION("scripts");
    char interp[SHEBANG_MAX], arg[SHEBANG_MAX];
    CHECK(parse("#!/bin/sh\necho\n", interp, arg) == 0 && !strcmp(interp, "/bin/sh") && !*arg);
    CHECK(parse("#! /usr/bin/env python3 -u \t\r\nx", interp, arg) == 0 && !strcmp(interp, "/usr/bin/env") &&
          !strcmp(arg, "python3 -u"));
    CHECK(parse("#!/bin/sh", interp, arg) == 0 && !strcmp(interp, "/bin/sh"));
    CHECK(parse("\177ELF", interp, arg) == 1 && parse("#", interp, arg) == 1 && parse("", interp, arg) == 1);
    CHECK(parse("#!\n", interp, arg) == -1 && parse("#!sh\n", interp, arg) == -1);
    CHECK(shebang_parse("#!/bin/sh\0x\n", 12, interp, arg) == -1);
    char big[SHEBANG_MAX + 20];
    memset(big, 'a', sizeof(big));
    memcpy(big, "#!/", 3);
    CHECK(shebang_parse(big, sizeof(big), interp, arg) == -1);
    CHECK(shebang_parse(big, SHEBANG_MAX, interp, arg) == -1);
    return test_end("devmark_test");
}
