/* Names and paths of helper programs (proc/helper.c, docs/packages/helpers.md) */
#include <string.h>
#include "helper.h"
#include "test.h"

int main(void)
{
    char out[128], id[HELPER_NAME_MAX];

    SECTION("names");
    CHECK(helper_name_ok("ladybird-render") && helper_name_ok("a") && helper_name_ok("0123456789012345678901234567890"));
    CHECK(helper_name_ok("WPENetworkProcess") && helper_name_ok("A") && helper_name_ok("a_b"));
    const char *bad[] = { "", "-x", "_x", "a.b", "a/b", "..", "a b", "01234567890123456789012345678901" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(!helper_name_ok(bad[i]));

    SECTION("the path of a helper");
    CHECK(helper_path("browser", "net", out, sizeof(out)) && !strcmp(out, "/data/apps/browser/libexec/net"));
    CHECK(!helper_path("browser", "../x", out, sizeof(out)) && !helper_path("browser", "/system/apps/prefs", out, sizeof(out)));
    CHECK(!helper_path("..", "net", out, sizeof(out)) && !helper_path("browser", "net", out, 29));
    CHECK(helper_path("browser", "net", out, 31));
    CHECK(helper_path("browser", "WPENetworkProcess", out, sizeof(out)) && !helper_path("Browser", "net", out, sizeof(out)));

    SECTION("what is a helper");
    CHECK(helper_path_id("/data/apps/browser/libexec/net", id) && !strcmp(id, "browser"));
    CHECK(helper_path_id("/data/apps/browser/libexec/sub/net", id));         /* refused as a program on its own too */
    CHECK(!helper_path_id("/data/apps/browser/app.elf", id) && !helper_path_id("/data/apps/browser/libexecx", id));
    CHECK(!helper_path_id("/data/apps/browser/libexec", id) && !helper_path_id("/data/apps/.old-b/libexec/net", id));
    CHECK(!helper_path_id("/home/u/libexec/net", id) && !helper_path_id("/data/appsx/b/libexec/net", id));

    SECTION("what a process without files may read");
    CHECK(helper_own_file("browser", "/data/apps/browser/lib/libc.so.6"));
    CHECK(helper_own_file("browser", "/data/apps/browser/app.elf"));
    CHECK(!helper_own_file("browser", "/data/apps/browser") && !helper_own_file("browser", "/data/apps/browser/"));
    CHECK(!helper_own_file("browser", "/data/apps/browser2/lib/x") && !helper_own_file("browser2", "/data/apps/browser/x"));
    CHECK(!helper_own_file("browser", "/home/u/.appdata/browser/x") && !helper_own_file("browser", "/etc/passwd"));

    SECTION("who may start one");
    CHECK(helper_caller_ok("/data/apps/browser/app.elf", "browser"));
    CHECK(helper_caller_ok("/data/apps/browser/libexec/hub", "browser"));
    CHECK(helper_caller_ok("/data/apps/browser/libexec/WPE_Web-1", "browser"));
    CHECK(!helper_caller_ok("/data/apps/browser/libexec/hub", "other"));
    CHECK(!helper_caller_ok("/data/apps/browser/lib/x", "browser"));
    CHECK(!helper_caller_ok("/data/apps/browser/libexec/sub/x", "browser"));
    CHECK(!helper_caller_ok("/home/u/prog", "file-1a2b3c4d"));
    return test_end("helper_test");
}
