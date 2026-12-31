/* Who may compose (include/compose_gate.h), built twice: as a release has it, and with COMPOSER_ROOT. */
#include "compose_gate.h"
#include "test.h"

int main(void)
{
#ifdef COMPOSER_ROOT
    const bool from_disk = true;
    SECTION("COMPOSER_ROOT");
#else
    const bool from_disk = false;
    SECTION("without COMPOSER_ROOT");
#endif
    /* every combination: the role under the composer's account, or with the option a system program of root or
     * root's own unconfined program */
    for (int bits = 0; bits < 128; bits++) {
        const unsigned uid = bits & 64 ? COMPOSER_UID : bits & 1 ? 1000 : 0;
        const struct compose_caller c = { .uid = uid, .role = bits & 32, .is_system = bits & 2, .confined = bits & 4,
                                          .restricted = bits & 8, .roots_file = bits & 16 };
        bool want = c.role ? uid == COMPOSER_UID
                           : from_disk && !uid && (c.is_system || (!c.confined && !c.restricted && c.roots_file));
        CHECK(compose_may(&c) == want);
    }
    const struct compose_caller composer = { .uid = COMPOSER_UID, .role = true };
    const struct compose_caller account = { .uid = COMPOSER_UID, .confined = true, .roots_file = true };
    const struct compose_caller shell = { .uid = 0, .is_system = true };
    const struct compose_caller other = { .uid = 1000, .role = true };
    CHECK(compose_may(&composer));
    CHECK(!compose_may(&account));      /* after fork or exec: the account without the role */
    CHECK(!compose_may(&other));        /* the role under another account */
    CHECK(compose_may(&shell) == from_disk);

    /* the GPU: the role alone is enough, /dev/compose open or not, until it is given up */
    CHECK(compose_may_submit(&composer, false, false) && compose_may_submit(&composer, true, false));
    CHECK(!compose_may_submit(&composer, true, true));
    CHECK(compose_may_submit(&composer, false, true));      /* the failure was an earlier composer's */
    CHECK(!compose_may_submit(&account, false, false) && !compose_may_submit(&other, false, false));
    CHECK(!compose_may_submit(&other, true, false) && !compose_may_submit(&shell, false, false));
    CHECK(compose_may_submit(&shell, true, false) == from_disk && !compose_may_submit(&shell, true, true));

    CHECK(!compose_may_start(true) && compose_may_start(false));    /* spawn, execve, vfork and fork all ask this */
    CHECK(compose_uid_ok(COMPOSER_UID, true) && !compose_uid_ok(COMPOSER_UID, false));
    CHECK(compose_uid_ok(0, false) && compose_uid_ok(1000, false) && compose_uid_ok(-1, false));

    CHECK(compose_path("/dev/gpu0", true) == COMPOSE_PATH_DEVICE);
    CHECK(compose_path("/dev/compose", true) == COMPOSE_PATH_DEVICE);
    CHECK(compose_path("/dev/disk0", false) == COMPOSE_PATH_NEVER);
    CHECK(compose_path(COMPOSER_PATH, false) == COMPOSE_PATH_PACKAGE);
    CHECK(compose_path(COMPOSER_PKG_DIR, false) == COMPOSE_PATH_PACKAGE);
    CHECK(compose_path(COMPOSER_PKG_DIR "/lib/libc.so.6", true) == COMPOSE_PATH_NEVER);     /* read only */
    CHECK(compose_path(COMPOSER_PKG_DIR "-other/lib/libc.so.6", false) == COMPOSE_PATH_NEVER);
    CHECK(compose_path("/etc/ld.so.preload", false) == COMPOSE_PATH_NEVER);
    CHECK(compose_path("/etc/vulkan/icd.d/x.json", false) == COMPOSE_PATH_NEVER);
    CHECK(compose_path("/data/composer/composer", false) == COMPOSE_PATH_NEVER);
    CHECK(compose_path("/.local/share/vulkan", false) == COMPOSE_PATH_NEVER);
    return test_end("compose_gate_test");
}
