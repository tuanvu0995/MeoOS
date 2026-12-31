/* Host test of kernel/pkg_format.c: the checks every untrusted package goes through.   make pkg-test */
#include <stdio.h>
#include <string.h>
#include "pkg.h"
#include "appicon.h"

static int fails, checks;

#define CHECK(cond) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static struct pkg_header good_header(uint32_t total, int nfiles)
{
    struct pkg_header h;
    memset(&h, 0, sizeof(h));
    h.magic = PKG_MAGIC; h.format = PKG_FORMAT; h.arch = PKG_ARCH_AARCH64; h.total_size = total; h.nfiles = (uint16_t)nfiles;
    h.vcode = pkg_parse_version("1.2.3"); h.color = 0x336699;
    strcpy(h.id, "hello-pkg"); strcpy(h.name, "Hello"); strcpy(h.version, "1.2.3"); strcpy(h.glyph, "app");
    return h;
}

/* The whole file of a package whose files have these sizes */
static uint32_t total_of(int n, uint32_t bytes) { return 128 + 112 * (uint32_t)n + bytes + PKG_SIG_LEN; }

static struct pkg_file entry(const char *path, uint32_t size)
{
    struct pkg_file f;
    memset(&f, 0, sizeof(f));
    strncpy(f.path, path, sizeof(f.path) - 1);
    f.size = size;
    return f;
}

/* The header of a language package: one language.conf of that many bytes */
static struct pkg_header language_header(uint32_t size)
{
    struct pkg_header h = good_header(total_of(1, size), 1);
    memset(h.id, 0, sizeof(h.id)); memset(h.glyph, 0, sizeof(h.glyph));
    strcpy(h.id, "lang-rust"); h.color = 0; h.flags = PKG_HF_DATA;
    return h;
}

/* Its one entry, checked as the installer does */
static int scan_data(const char *path, uint32_t size)
{
    struct pkg_header h = language_header(size);
    struct pkg_scan s;
    pkg_scan_init(&s, &h);
    struct pkg_file f = entry(path, size);
    int r = pkg_scan_entry(&s, &f);
    return r ? r : pkg_scan_end(&s);
}

static void language_packages(void)
{
    CHECK(pkg_id_language("lang-rust")); CHECK(pkg_id_language("lang-c"));
    CHECK(!pkg_id_language("lang-")); CHECK(!pkg_id_language("lang")); CHECK(!pkg_id_language("my-lang-c"));

    struct pkg_header h = language_header(100), b;
    CHECK(pkg_check_header(&h, h.total_size, PKG_ARCH_AARCH64) == PKG_OK);
    b = h; b.flags = 0;                             CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_ID);  /* an app with a "lang-" id */
    b = h; strcpy(b.id, "hello-pkg");               CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_ID);  /* data with another id */
    b = h; memset(b.id, 0, sizeof(b.id)); strcpy(b.id, "lang-"); CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_ID);
    b = h; b.flags = 0; memset(b.id, 0, sizeof(b.id)); strcpy(b.id, "lang-"); CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_ID);
    b = h; b.flags |= 2;                            CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_FORMAT);
    b = h; b.color = 1;                             CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_DATA);
    b = h; strcpy(b.glyph, "app");                  CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_DATA);
    b = good_header(total_of(2, 100), 2); b.flags = PKG_HF_DATA; b.color = 0;
    memset(b.id, 0, sizeof(b.id)); memset(b.glyph, 0, sizeof(b.glyph)); strcpy(b.id, "lang-c");
    CHECK(pkg_check_header(&b, b.total_size, 1) == PKG_E_DATA);                                             /* a second file */

    CHECK(scan_data("language.conf", 100) == PKG_OK); CHECK(scan_data("language.conf", PKG_LANG_MAX) == PKG_OK);
    CHECK(scan_data("language.conf", PKG_LANG_MAX + 1) == PKG_E_DATA);
    CHECK(scan_data("app.elf", 100) == PKG_E_DATA); CHECK(scan_data("Language.conf", 100) == PKG_E_DATA);
    CHECK(scan_data("x/language.conf", 100) == PKG_E_DATA); CHECK(scan_data("libexec/tool", 100) == PKG_E_DATA);
}

/* Check a package of n files of `each` bytes (or sizes[i]) as the installer does: PKG_OK or the first refusal */
static int scan(const char *const *paths, int n, uint32_t each, const uint32_t *sizes)
{
    uint32_t bytes = 0;
    for (int i = 0; i < n; i++) bytes += sizes ? sizes[i] : each;
    struct pkg_header h = good_header(total_of(n, bytes), n);
    struct pkg_scan s;
    pkg_scan_init(&s, &h);
    for (int i = 0; i < n; i++) {
        struct pkg_file f = entry(paths[i], sizes ? sizes[i] : each);
        int r = pkg_scan_entry(&s, &f);
        if (r) return r;
    }
    return pkg_scan_end(&s);
}

/* A system app update: entries of these names and sizes */
static int scan_system(const char *const *paths, int n, const uint32_t *sizes)
{
    uint32_t bytes = 0;
    for (int i = 0; i < n; i++) bytes += sizes[i];
    struct pkg_header h = good_header(total_of(n, bytes), n);
    h.flags = PKG_HF_SYSAPP;
    int r = pkg_check_header(&h, h.total_size, PKG_ARCH_AARCH64);
    if (r) return r;
    struct pkg_scan s;
    pkg_scan_init(&s, &h);
    for (int i = 0; i < n; i++) {
        struct pkg_file f = entry(paths[i], sizes[i]);
        if ((r = pkg_scan_entry(&s, &f)) != PKG_OK) return r;
    }
    return pkg_scan_end(&s);
}

struct image { const uint8_t *p; uint32_t n; };

static int read_image(void *ctx, uint32_t off, void *buf, uint32_t n)
{
    const struct image *im = ctx;
    if (off > im->n || n > im->n - off) return -1;
    memcpy(buf, im->p + off, n);
    return 0;
}

/* A system app update of an app.elf of elf bytes and an app.sys of PKG_SYSAPP_RECORD_MIN bytes of `fill` */
static void system_image(uint8_t *to, uint32_t elf, uint8_t fill)
{
    struct pkg_header h = good_header(total_of(2, elf + PKG_SYSAPP_RECORD_MIN), 2);
    h.flags = PKG_HF_SYSAPP;
    memcpy(to, &h, sizeof(h));
    struct pkg_file f = entry("app.elf", elf);
    uint8_t *at = to + sizeof(h);
    memcpy(at, &f, sizeof(f));
    at += sizeof(f) + elf;
    f = entry("app.sys", PKG_SYSAPP_RECORD_MIN);
    memcpy(at, &f, sizeof(f));
    memset(at + sizeof(f), fill, PKG_SYSAPP_RECORD_MIN);
    for (int i = 0; i < 4; i++) at[sizeof(f) + PKG_SYSAPP_VERSION_AT + i] = (uint8_t)(2000000u >> (8 * i));
}

static void system_app_updates(void)
{
    const char *two[] = { "app.elf", "app.sys" }, *swapped[] = { "app.sys", "app.elf" }, *other[] = { "app.elf", "app.ico" };
    const char *three[] = { "app.elf", "app.sys", "x" };
    uint32_t good[] = { 4096, PKG_SYSAPP_RECORD_MIN }, small[] = { 63, PKG_SYSAPP_RECORD_MIN };
    uint32_t short_record[] = { 4096, PKG_SYSAPP_RECORD_MIN - 1 }, long_record[] = { 4096, PKG_SYSAPP_RECORD_MAX + 1 };
    uint32_t three_sizes[] = { 4096, PKG_SYSAPP_RECORD_MIN, 1 };
    CHECK(scan_system(two, 2, good) == PKG_OK);
    CHECK(scan_system(swapped, 2, good) == PKG_E_PATH);
    CHECK(scan_system(other, 2, good) == PKG_E_PATH);
    CHECK(scan_system(two, 1, good) == PKG_E_FORMAT);
    CHECK(scan_system(three, 3, three_sizes) == PKG_E_FORMAT);
    CHECK(scan_system(two, 2, small) == PKG_E_EXEC);
    CHECK(scan_system(two, 2, short_record) == PKG_E_FORMAT);
    CHECK(scan_system(two, 2, long_record) == PKG_E_FORMAT);

    struct pkg_header h = good_header(total_of(2, 8192), 2);
    h.flags = PKG_HF_SYSAPP | PKG_HF_DEPS;
    CHECK(pkg_check_header(&h, h.total_size, PKG_ARCH_AARCH64) == PKG_E_FORMAT);

    /* the approval target is the SHA-256 of app.sys, wherever app.elf ends */
    static uint8_t file[1024];
    char target[PKG_TARGET_LEN], same_record[PKG_TARGET_LEN], changed[PKG_TARGET_LEN], revert[PKG_TARGET_LEN];
    struct image im = { file, sizeof(file) };
    CHECK(!pkg_system_target(read_image, &im, target));                 /* not a package */
    system_image(file, 64, 0x11);
    CHECK(pkg_system_target(read_image, &im, target) && !strncmp(target, "sha256:", 7));
    CHECK(!strcmp(target + 71, " 2000000 hello-pkg"));         /* app.sys's version, not the header's name */
    system_image(file, 128, 0x11);
    CHECK(pkg_system_target(read_image, &im, same_record) && !strcmp(target, same_record));
    system_image(file, 64, 0x22);
    CHECK(pkg_system_target(read_image, &im, changed) && strcmp(target, changed));
    im.n = 300;                                                         /* cut short inside app.sys */
    CHECK(!pkg_system_target(read_image, &im, target));
    pkg_revert_target("editor", revert);
    pkg_revert_target("video", changed);
    CHECK(!strcmp(revert + 71, " 0 Editor") && strcmp(revert, changed));
}

/* A package with flag PKG_HF_DEPS: its app.deps, then files of 64 bytes each */
static int scan_deps(const char *deps, const char *const *paths, int n)
{
    uint32_t len = (uint32_t)strlen(deps);
    struct pkg_header h = good_header(total_of(n + 1, len + 64u * (uint32_t)n), n + 1);
    h.flags = PKG_HF_DEPS;
    struct pkg_scan s;
    struct pkg_deps d;
    pkg_scan_init(&s, &h);
    struct pkg_file f = entry(PKG_DEPS_NAME, len);
    int r = pkg_scan_entry(&s, &f);
    if (!r) r = pkg_scan_deps(&s, deps, len, &d);
    for (int i = 0; i < n && !r; i++) {
        f = entry(paths[i], 64);
        r = pkg_scan_entry(&s, &f);
    }
    return r ? r : pkg_scan_end(&s);
}

static int parse(const char *text, struct pkg_deps *d) { return pkg_parse_deps(text, strlen(text), d); }

static void test_dependencies(void)
{
    struct pkg_deps d;
    CHECK(parse("library 3\n", &d) == PKG_OK && d.abi == 3 && !d.n);
    CHECK(parse("depends webkit 3 2.1.0\ndepends other 65535\n", &d) == PKG_OK && !d.abi && d.n == 2);
    CHECK(!strcmp(d.on[0].id, "webkit") && d.on[0].abi == 3 && d.on[0].min_vcode == pkg_parse_version("2.1.0"));
    CHECK(d.on[1].abi == 65535 && !d.on[1].min_vcode);
    const char *bad[] = { "", "library 0\n", "library 65536\n", "library 3", "library 3 4\n", "library 3\nlibrary 3\n",
                          "library 3\ndepends webkit 1\n", "depends webkit 1\nlibrary 3\n", "depends webkit\n",
                          "depends Web 1\n", "depends webkit x\n", "depends webkit 1 x\n", "depends a 1\ndepends a 1\n",
                          "depends a 1\ndepends b 1\ndepends c 1\ndepends d 1\ndepends e 1\n", "needs webkit 1\n", "\n" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(parse(bad[i], &d) == PKG_E_FORMAT);

    const char *app[] = { "app.elf" }, *lib[] = { "lib/a.so", "libexec/WebProcess" }, *upper[] = { "LICENSE", "app.elf" };
    CHECK(scan_deps("depends webkit 3\n", app, 1) == PKG_OK);
    CHECK(scan_deps("depends webkit 3\n", upper, 2) == PKG_OK);         /* app.deps is outside the order */
    CHECK(scan_deps("depends webkit 3\n", lib, 2) == PKG_E_EXEC);       /* an app needs app.elf */
    CHECK(scan_deps("library 3\n", lib, 2) == PKG_OK);
    CHECK(scan_deps("library 3\n", app, 1) == PKG_E_LIBRARY);
    const char *twice[] = { "app.deps" };
    CHECK(scan_deps("library 3\n", twice, 1) == PKG_E_PATH);
    const char *cases[] = { "libexec/WebProcess", "libexec/webprocess" };
    CHECK(scan_deps("library 3\n", cases, 2) == PKG_E_HELPER);
    const char *without[] = { "app.deps", "app.elf" };
    CHECK(scan(without, 2, 64, NULL) == PKG_E_PATH);                    /* no flag, no app.deps */
    struct pkg_header h = good_header(total_of(1, 64), 1);
    h.flags = 8;                                                        /* a flag nobody knows */
    CHECK(pkg_check_header(&h, h.total_size, PKG_ARCH_AARCH64) == PKG_E_FORMAT);
    CHECK(pkg_helper_name_ok("WPEWebProcess")); CHECK(!pkg_helper_name_ok("-a")); CHECK(!pkg_helper_name_ok("a.b"));
    CHECK(!pkg_id_ok("WebKit")); CHECK(pkg_id_vendor_only("webkit")); CHECK(!pkg_id_vendor_only("webkit2"));
    CHECK(pkg_id_vendor_only("lara")); CHECK(pkg_id_vendor_only("media-codecs")); CHECK(!pkg_id_vendor_only("laravel"));
}

int main(void)
{
    system_app_updates();
    /* ids */
    CHECK(pkg_id_ok("hello-pkg")); CHECK(pkg_id_ok("a")); CHECK(pkg_id_ok("0123456789012345678901234567890"));
    CHECK(!pkg_id_ok("")); CHECK(!pkg_id_ok("01234567890123456789012345678901")); CHECK(!pkg_id_ok("Hello"));
    CHECK(!pkg_id_ok("a.b")); CHECK(!pkg_id_ok("a/b")); CHECK(!pkg_id_ok("a:b")); CHECK(!pkg_id_ok("a_b"));
    CHECK(!pkg_id_ok("..")); CHECK(!pkg_id_ok(".staging-x")); CHECK(!pkg_id_ok("-x")); CHECK(!pkg_id_ok("a b"));

    language_packages();

    /* ids the system hands out itself are never a package (development builds, loose programs) */
    CHECK(pkg_id_reserved("dev-hello")); CHECK(pkg_id_reserved("file-1a2b3c4d")); CHECK(pkg_id_reserved("dev-")); CHECK(pkg_id_reserved("file-"));
    CHECK(!pkg_id_reserved("dev")); CHECK(!pkg_id_reserved("developer")); CHECK(!pkg_id_reserved("files")); CHECK(!pkg_id_reserved("my-dev-app"));
    CHECK(!pkg_id_reserved("hello-pkg")); CHECK(!pkg_id_reserved(""));
    /* "meo-" is the vendor's: not refused by the header check, which does not know the signer */
    CHECK(pkg_id_vendor_only("meo-devd")); CHECK(pkg_id_vendor_only("meo-")); CHECK(!pkg_id_reserved("meo-devd"));
    CHECK(!pkg_id_vendor_only("meo")); CHECK(!pkg_id_vendor_only("senior")); CHECK(!pkg_id_vendor_only("my-meo-app")); CHECK(!pkg_id_vendor_only(""));
    test_dependencies();
    for (int e = PKG_E_IO; e >= PKG_E_HASH; e--) {
        CHECK(strcmp(pkg_strerror(e), "unknown error") != 0);
        CHECK(strlen(pkg_strerror(e)) <= 41);
    }
    {
        struct pkg_header r = good_header(1000, 1);
        CHECK(pkg_check_header(&r, 1000, PKG_ARCH_AARCH64) == PKG_OK);
        memset(r.id, 0, sizeof(r.id)); strcpy(r.id, "dev-hello");
        CHECK(pkg_check_header(&r, 1000, PKG_ARCH_AARCH64) == PKG_E_ID);
        memset(r.id, 0, sizeof(r.id)); strcpy(r.id, "file-1a2b3c4d");
        CHECK(pkg_check_header(&r, 1000, PKG_ARCH_AARCH64) == PKG_E_ID);
        memset(r.id, 0, sizeof(r.id)); strcpy(r.id, "developer");
        CHECK(pkg_check_header(&r, 1000, PKG_ARCH_AARCH64) == PKG_OK);
    }

    /* names a user takes for the system (refused for third parties only) */
    CHECK(strcmp(pkg_system_app_name("prefs"), "Settings") == 0); CHECK(!pkg_system_app_name("permd")); CHECK(!pkg_system_app_name("Files"));
    CHECK(pkg_looks_like_system("my-app", "Terminal")); CHECK(pkg_looks_like_system("my-app", "  task manager ")); CHECK(pkg_looks_like_system("my-app", "EDITOR"));
    CHECK(pkg_looks_like_system("my-app", "System")); CHECK(pkg_looks_like_system("my-app", "MeoOS")); CHECK(pkg_looks_like_system("my-app", " updates"));
    CHECK(pkg_looks_like_system("system", "Mine")); CHECK(pkg_looks_like_system("meoos", "Mine")); CHECK(pkg_looks_like_system("files", "Mine"));
    CHECK(pkg_looks_like_system("textedit", "Mine")); CHECK(pkg_looks_like_system("updates", "Mine")); CHECK(pkg_looks_like_system("settings", "Mine"));
    CHECK(!pkg_looks_like_system("hello-pkg", "Hello Package")); CHECK(!pkg_looks_like_system("my-files", "My Files")); CHECK(!pkg_looks_like_system("term", "Termina"));
    CHECK(!pkg_looks_like_system("my-app", "Terminals")); CHECK(!pkg_looks_like_system("my-app", "Task  Manager")); CHECK(!pkg_looks_like_system("timer-app", "Timer"));

    /* app icons: what the installer accepts of the two formats (tests/host/test_appicon.c has the rest) */
    {
        static uint8_t icon[APPICON_BYTES + 1];
        memcpy(icon, "C3IC", 4); icon[4] = APPICON_VERSION;
        CHECK(APPICON_BYTES == 14408); CHECK(APPICON_V2_BYTES == 2696); CHECK(APPICON_VERSION == 3);
        CHECK(appicon_check(icon, APPICON_BYTES) == 0);
        CHECK(appicon_check(icon, APPICON_BYTES - 1) != 0); CHECK(appicon_check(icon, APPICON_BYTES + 1) != 0);
        icon[8] = 1; CHECK(appicon_check(icon, APPICON_BYTES) != 0); icon[8] = 0;                 /* color 0 */
        icon[8 + 1024] = 1; CHECK(appicon_check(icon, APPICON_BYTES) != 0); icon[8 + 1024] = 0;   /* outside the tile */
        icon[4] = 2; icon[5] = 3;
        CHECK(appicon_check(icon, APPICON_V2_BYTES) == 0); CHECK(appicon_check(icon, APPICON_BYTES) != 0);
        icon[5] = APPICON_ACCENTS; CHECK(appicon_check(icon, APPICON_V2_BYTES) != 0);
    }
    {   /* a file named icon.c3icon must have exactly the size of an icon of either format */
        static const char *const p[] = { "app.elf", "icon.c3icon" };
        uint32_t size[2] = { 100, APPICON_BYTES };
        CHECK(scan(p, 2, 0, size) == PKG_OK);
        size[1] = APPICON_V2_BYTES; CHECK(scan(p, 2, 0, size) == PKG_OK);
        size[1] = APPICON_BYTES - 1; CHECK(scan(p, 2, 0, size) == PKG_E_ICON);
        size[1] = APPICON_BYTES + 4; CHECK(scan(p, 2, 0, size) == PKG_E_ICON);
    }

    /* paths */
    CHECK(pkg_path_ok("app.elf")); CHECK(pkg_path_ok("res/img/a_1.png")); CHECK(pkg_path_ok("a/b/c/d/e"));
    CHECK(!pkg_path_ok("")); CHECK(!pkg_path_ok("/etc/passwd")); CHECK(!pkg_path_ok("../x")); CHECK(!pkg_path_ok("a/../x"));
    CHECK(!pkg_path_ok("a/./x")); CHECK(!pkg_path_ok("a//x")); CHECK(!pkg_path_ok("a/")); CHECK(!pkg_path_ok(".hidden"));
    CHECK(!pkg_path_ok("a/.hidden")); CHECK(!pkg_path_ok("a\\b")); CHECK(!pkg_path_ok("a b")); CHECK(pkg_path_ok("a/b/c/d/e/f/g/h/i")); CHECK(!pkg_path_ok("a/b/c/d/e/f/g/h/i/j"));
    CHECK(!pkg_path_ok("x/.."));
    {
        char p[PKG_PATH_MAX + 1];
        memset(p, 'a', sizeof(p));
        p[PKG_NAME_MAX] = 0;        CHECK(pkg_path_ok(p));                 /* the longest name */
        p[PKG_NAME_MAX] = 'a'; p[PKG_NAME_MAX + 1] = 0; CHECK(!pkg_path_ok(p));
        p[PKG_NAME_MAX] = 'a'; p[PKG_NAME_MAX + 1] = 'a'; p[20] = '/'; p[70] = '/'; p[PKG_PATH_MAX - 1] = 0;
        CHECK(strlen(p) == PKG_PATH_MAX - 1 && pkg_path_ok(p));             /* the longest path */
        p[PKG_PATH_MAX - 1] = 'a'; p[PKG_PATH_MAX] = 0; CHECK(!pkg_path_ok(p));
    }

    CHECK(pkg_path_ok("lib/libstdc++.so.6")); CHECK(pkg_path_ok("+x/a+b")); CHECK(!pkg_path_ok("lib/a*b"));

    /* the longest path follows from the id: "/data/apps/.staging-<id>/<path>" and its NUL fit 128 bytes */
    CHECK(pkg_path_max("a") == 105); CHECK(pkg_path_max("ladybird") == 98);
    CHECK(pkg_path_max("0123456789012345678901234567890") == 75);
    {
        static const char *const ids[] = { "a", "ladybird", "0123456789012345678901234567890" };
        for (int k = 0; k < 3; k++) {
            size_t max = pkg_path_max(ids[k]);
            CHECK(strlen(PKG_APPS_DIR "/" PKG_STAGING) + strlen(ids[k]) + 1 + max + 1 == PKG_FULL_PATH_MAX);
            char longest[PKG_PATH_MAX];
            memset(longest, 'b', sizeof(longest));
            longest[0] = 'c'; longest[PKG_NAME_MAX] = '/';          /* sorts after "app.elf" */
            for (size_t len = max; len <= max + 1; len++) {
                longest[len] = 0;
                struct pkg_header ih = good_header(total_of(2, 200), 2);
                memset(ih.id, 0, sizeof(ih.id)); strcpy(ih.id, ids[k]);
                struct pkg_scan s;
                pkg_scan_init(&s, &ih);
                struct pkg_file f = entry("app.elf", 100);
                CHECK(pkg_scan_entry(&s, &f) == PKG_OK);
                f = entry(longest, 100);
                CHECK(pkg_scan_entry(&s, &f) == (len == max ? PKG_OK : PKG_E_PATHLEN));
                longest[len] = 'b';
            }
        }
    }

    /* versions */
    CHECK(pkg_parse_version("1.0.0") == 1u << 20); CHECK(pkg_parse_version("1.2.3") == (1u << 20 | 2u << 10 | 3));
    CHECK(pkg_parse_version("2") == 2u << 20); CHECK(pkg_parse_version("1.2.3") < pkg_parse_version("1.10.0"));
    CHECK(!pkg_parse_version("")); CHECK(!pkg_parse_version("1.")); CHECK(!pkg_parse_version("1.2.3.4"));
    CHECK(!pkg_parse_version("1024")); CHECK(!pkg_parse_version("v1")); CHECK(!pkg_parse_version("1..2"));

    /* header */
    uint32_t total = total_of(2, 200);
    struct pkg_header h = good_header(total, 2), b;
    CHECK(pkg_check_header(&h, total, PKG_ARCH_AARCH64) == PKG_OK);
    CHECK(pkg_check_header(&h, total, PKG_ARCH_X86_64) == PKG_E_ARCH);
    CHECK(pkg_check_header(&h, total + 1, PKG_ARCH_AARCH64) == PKG_E_FORMAT);
    b = h; b.magic ^= 1;                    CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.format = 1;                    CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.nfiles = 0;                    CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.nfiles = PKG_MAX_FILES + 1;    CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.nfiles = 3;                    CHECK(pkg_check_header(&b, 128 + 64, 1) == PKG_E_FORMAT);
    b = h; strcpy(b.id, "a.b");             CHECK(pkg_check_header(&b, total, 1) == PKG_E_ID);
    b = h; strcpy(b.id, "../x");            CHECK(pkg_check_header(&b, total, 1) == PKG_E_ID);
    b = h; memset(b.id, 'a', sizeof(b.id)); CHECK(pkg_check_header(&b, total, 1) == PKG_E_ID);
    b = h; b.id[20] = 'x';                  CHECK(pkg_check_header(&b, total, 1) == PKG_E_ID);       /* text after the NUL */
    b = h; strcpy(b.name, "a\nid=x");       CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; strcpy(b.name, "a=b");           CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; memset(b.name, 'n', sizeof(b.name)); CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.vcode++;                       CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; strcpy(b.glyph, "a/b");          CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.flags = 8;                     CHECK(pkg_check_header(&b, total, 1) == PKG_E_FORMAT);
    b = h; b.total_size = PKG_MAX_SIZE + 1; CHECK(pkg_check_header(&b, PKG_MAX_SIZE + 1, 1) == PKG_E_FORMAT);

    /* the entries */
    const char *ok[] = { "app.elf", "res/a.txt" };
    CHECK(scan(ok, 2, 100, NULL) == PKG_OK);
    const char *noexec[] = { "main", "res/a.txt" };
    CHECK(scan(noexec, 2, 100, NULL) == PKG_E_EXEC);
    const char *up[] = { "../../etc/passwd", "app.elf" };
    CHECK(scan(up, 2, 100, NULL) == PKG_E_PATH);
    const char *abs_[] = { "/etc/passwd", "app.elf" };
    CHECK(scan(abs_, 2, 100, NULL) == PKG_E_PATH);
    const char *info[] = { "app.elf", "pkg.info" };
    CHECK(scan(info, 2, 100, NULL) == PKG_E_PATH);
    const char *dup[] = { "app.elf", "app.elf" };
    CHECK(scan(dup, 2, 100, NULL) == PKG_E_PATH);
    const char *clash[] = { "app.elf", "app.elf/x" };
    CHECK(scan(clash, 2, 100, NULL) == PKG_E_PATH);
    const char *unsorted[] = { "res/a.txt", "app.elf" };
    CHECK(scan(unsorted, 2, 100, NULL) == PKG_E_PATH);
    /* '/' sorts first, so a file and a folder of one name are neighbours also with "a-x" or "a.x" around */
    const char *order[] = { "a/b", "a/c", "a-x", "a.x", "app.elf" };
    CHECK(scan(order, 5, 100, NULL) == PKG_OK);
    const char *apart[] = { "a", "a/b", "a-x", "app.elf" };
    CHECK(scan(apart, 4, 100, NULL) == PKG_E_PATH);
    const char *bytes_order[] = { "a-x", "a/b", "app.elf" };
    CHECK(scan(bytes_order, 3, 100, NULL) == PKG_E_PATH);
    const char *bare[] = { "app.elf", "libexec" };
    CHECK(scan(bare, 2, 100, NULL) == PKG_E_HELPER);
    const char *helper[] = { "app.elf", "libexec/ladybird-hub" };
    CHECK(scan(helper, 2, 100, NULL) == PKG_OK);
    const char *sub[] = { "app.elf", "libexec/x/y" };
    CHECK(scan(sub, 2, 100, NULL) == PKG_E_HELPER);
    const char *badname[] = { "app.elf", "libexec/tool.sh" };
    CHECK(scan(badname, 2, 100, NULL) == PKG_E_HELPER);
    {
        const uint32_t tiny[2] = { 100, 10 };
        CHECK(scan(helper, 2, 0, tiny) == PKG_E_HELPER);
        const uint32_t small[2] = { 10, 100 };
        CHECK(scan(ok, 2, 0, small) == PKG_E_EXEC);
    }
    {   /* at most PKG_MAX_HELPERS helpers */
        static char names[PKG_MAX_HELPERS + 2][32];
        static const char *p[PKG_MAX_HELPERS + 2];
        p[0] = "app.elf";
        for (int i = 1; i < PKG_MAX_HELPERS + 2; i++) { snprintf(names[i], sizeof(names[i]), "libexec/h%03d", i); p[i] = names[i]; }
        CHECK(scan(p, PKG_MAX_HELPERS + 1, 100, NULL) == PKG_OK);
        CHECK(scan(p, PKG_MAX_HELPERS + 2, 100, NULL) == PKG_E_HELPER);
    }
    {   /* sizes against what the header says is there */
        struct pkg_header sh = good_header(total_of(1, 100), 1);
        struct pkg_scan s;
        struct pkg_file f = entry("app.elf", 101);
        pkg_scan_init(&s, &sh); CHECK(pkg_scan_entry(&s, &f) == PKG_E_FORMAT);       /* past the end */
        f.size = 0xFFFFFFF0u; pkg_scan_init(&s, &sh); CHECK(pkg_scan_entry(&s, &f) == PKG_E_FORMAT);  /* wraps */
        f.size = 99; pkg_scan_init(&s, &sh);
        CHECK(pkg_scan_entry(&s, &f) == PKG_OK); CHECK(pkg_scan_end(&s) == PKG_E_FORMAT);            /* a gap */
        f.size = 100; pkg_scan_init(&s, &sh);
        CHECK(pkg_scan_entry(&s, &f) == PKG_OK); CHECK(pkg_scan_end(&s) == PKG_OK);
        CHECK(pkg_scan_entry(&s, &f) == PKG_E_FORMAT);                               /* more entries than the header says */
        sh = good_header(total_of(2, 100), 2); pkg_scan_init(&s, &sh);
        CHECK(pkg_scan_entry(&s, &f) == PKG_OK); CHECK(pkg_scan_end(&s) == PKG_E_FORMAT);            /* one is missing */
        memset(f.path, 'a', sizeof(f.path)); pkg_scan_init(&s, &sh); CHECK(pkg_scan_entry(&s, &f) == PKG_E_PATH);  /* no NUL */
    }

    /* app.tasks */
    struct pkg_task t[PKG_TASKS_MAX];
#define TASKS(s) pkg_parse_tasks(s, strlen(s), t)
    CHECK(TASKS("") == 0);
    CHECK(TASKS("sync timer:900 bin/sync\nui login app.elf\n") == 2);
    CHECK(t[0].start == PKG_TASK_TIMER && t[0].period_s == 900 && !strcmp(t[0].exec, "bin/sync") && !strcmp(t[0].name, "sync"));
    CHECK(t[1].start == PKG_TASK_LOGIN && !t[1].period_s && !strcmp(t[1].exec, "app.elf"));
    CHECK(TASKS("a manual app.elf\n") == 1 && t[0].start == PKG_TASK_MANUAL);
    CHECK(TASKS("a timer:60 app.elf\n") == 1);
    CHECK(TASKS("a timer:59 app.elf\n") == -1);
    CHECK(TASKS("a timer:99999999999 app.elf\n") == -1);
    CHECK(TASKS("a timer: app.elf\n") == -1);
    CHECK(TASKS("a boot app.elf\n") == -1);
    CHECK(TASKS("a login ../x\n") == -1);
    CHECK(TASKS("a login /bin/x\n") == -1);
    CHECK(TASKS("a login app.elf x\n") == -1);
    CHECK(TASKS("a login libexec/tool\n") == -1);                           /* a helper is never a task */
    CHECK(TASKS("A login app.elf\n") == -1);
    CHECK(TASKS("a.b login app.elf\n") == -1);
    CHECK(TASKS("abcdefghijklmnop login app.elf\n") == -1);
    CHECK(TASKS("a login app.elf") == -1);                                  /* cut short */
    CHECK(TASKS("a login app.elf\na manual app.elf\n") == -1);
    CHECK(TASKS("a login app.elf\nb login app.elf\nc login app.elf\nd login app.elf\n") == 4);
    CHECK(TASKS("a login app.elf\nb login app.elf\nc login app.elf\nd login app.elf\ne login app.elf\n") == -1);

    /* app.elf */
    uint8_t elf[20] = { 0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 183, 0 };
    CHECK(pkg_check_elf(elf, 20, PKG_ARCH_AARCH64, false) == PKG_OK);
    CHECK(pkg_check_elf(elf, 20, PKG_ARCH_X86_64, false) == PKG_E_ARCH);
    CHECK(pkg_check_elf(elf, 19, PKG_ARCH_AARCH64, false) == PKG_E_EXEC);
    elf[16] = 3; CHECK(pkg_check_elf(elf, 20, PKG_ARCH_AARCH64, false) == PKG_E_EXEC); elf[16] = 2;
    elf[16] = 3; CHECK(pkg_check_elf(elf, 20, PKG_ARCH_AARCH64, true) == PKG_OK); elf[16] = 1;
    CHECK(pkg_check_elf(elf, 20, PKG_ARCH_AARCH64, true) == PKG_E_EXEC); elf[16] = 2;
    elf[4] = 1;  CHECK(pkg_check_elf(elf, 20, PKG_ARCH_AARCH64, false) == PKG_E_EXEC); elf[4] = 2;
    elf[0] = 0;  CHECK(pkg_check_elf(elf, 20, PKG_ARCH_AARCH64, false) == PKG_E_EXEC);

    printf("pkg format: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
