/* oldicons: the calls that hand out app icons, as a program built for ABI 10 makes them
 * (docs/system/app-kernel-split.md, "Old programs"). Run by tests/cases/50_old_icons.py, as root:
 *
 *   oldicons <package.c3pkg>       a package with an icon of format 3, only verified, never installed
 *
 * Each buffer has the size such a program has; what follows it must stay as it was. Ends with 0 when all is. */
#include "appicon.h"
#include "c3os.h"
#include "c3sys.h"
#include "pkg.h"
#include "win.h"

#define GUARD      16384                    /* more than a format 3 icon is longer than a format 2 one */
#define MARK       0xA5
#define OLD_APP    (offsetof(struct win_app, icon) + APPICON_V2_BYTES)

static int bad;
static uint8_t buf[sizeof(struct win_app) + GUARD];

static void check(const char *what, bool ok)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
}

static void mark(void) { memset(buf, MARK, sizeof(buf)); }

static bool untouched(size_t from)
{
    while (from < sizeof(buf)) if (buf[from++] != MARK) return false;
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    int apps = 0;
    bool kept = true, empty = true;
    for (mark(); SC2(C3_app_list_abi10, apps, buf) == 1; apps++, mark()) {
        const struct win_app *a = (const struct win_app *)buf;
        kept = kept && untouched(OLD_APP);
        empty = empty && a->icon_len <= APPICON_V2_BYTES;
    }
    check("app_list: apps are listed", apps > 0);
    check("app_list: nothing past the old struct", kept);
    check("app_list: no icon longer than the old one", empty);

    mark();
    check("pkg_icon: a new icon is not found", SC2(C3_pkg_icon_abi10, "explorer", buf) == -PKG_E_NOTFOUND);
    check("pkg_icon: nothing is written", untouched(0));
    mark();
    check("pkg_icon: the new number gives it", SC2(C3_pkg_icon, "explorer", buf) == 0 && !appicon_check(buf, APPICON_BYTES));

    struct pkg_info info;
    mark();
    check("pkg_install: verifies", SC4(C3_pkg_install_abi10, argv[1], PKG_F_VERIFY_ONLY, &info, buf) == 0);
    check("pkg_install: no icon for the old program", !info.icon && untouched(0));

    struct pkg_progress pr = { 0 };
    check("pkg_progress: a job starts",
          SC4(C3_pkg_install_abi10, argv[1], PKG_F_VERIFY_ONLY | PKG_F_BACKGROUND, 0, 0) == 0);
    mark();
    for (int i = 0; i < 600; i++) {
        if (SC2(C3_pkg_progress_abi10, &pr, buf) || pr.state != PKG_JOB_RUNNING) break;
        sleep_ms(100);
    }
    check("pkg_progress: the job ends well", pr.state == PKG_JOB_DONE && !pr.err);
    check("pkg_progress: no icon for the old program", !pr.info.icon && untouched(0));
    return bad != 0;
}
