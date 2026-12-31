/* Host-side tests for kernel/sandbox_core.c: manifest validation, grant table, path rule, grant store.
 * Run with tools/sandbox-test.sh (needs only the build machine's C compiler). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sandbox.h"
#include "pkg.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static struct sbx_manifest mk(uint32_t request, uint32_t flags)
{
    struct sbx_manifest m = { SBX_MANIFEST_VERSION, sizeof(struct sbx_manifest), request, flags, 0 };
    return m;
}

static int reg(const char *id, const char *name, const char *cmd, uint32_t request, uint32_t flags, bool system)
{
    struct sbx_manifest m = mk(request, flags);
    return sbx_core_register(id, name, cmd, &m, system);
}

#define U 1000                              /* the user most tests act as */
#define DOCS SBX_BIT(SBX_FILES_DOCUMENTS)
#define ALLF SBX_BIT(SBX_FILES_ALL)
#define CLIP SBX_BIT(SBX_CLIPBOARD)
#define NET  SBX_BIT(SBX_NETWORK)

static void test_manifest(void)
{
    struct sbx_manifest m = mk(DOCS | NET, 0), out;
    CHECK(sizeof(m) == 16);
    CHECK(sbx_manifest_parse(&m, sizeof(m), &out) == 0 && out.request == (DOCS | NET));
    CHECK(sbx_manifest_parse(&m, sizeof(m), NULL) == 0);
    CHECK(sbx_manifest_parse(&m, sizeof(m) - 1, &out) == SBX_E_SIZE);
    CHECK(sbx_manifest_parse(NULL, 16, &out) == SBX_E_SIZE);
    struct sbx_manifest b = m; b.version = 2;
    CHECK(sbx_manifest_parse(&b, sizeof(b), &out) == SBX_E_VERSION);
    b = m; b.size = 20;
    CHECK(sbx_manifest_parse(&b, sizeof(b), &out) == SBX_E_SIZE);
    b = m; b.request = 1u << SBX_COUNT;
    CHECK(sbx_manifest_parse(&b, sizeof(b), &out) == SBX_E_BITS);
    b = m; b.flags = SBX_FLAG_MULTI_INSTANCE;
    CHECK(sbx_manifest_parse(&b, sizeof(b), &out) == 0 && out.flags == SBX_FLAG_MULTI_INSTANCE);
    b = m; b.flags = SBX_FLAGS_KNOWN + 1;                  /* the lowest bit nobody defined */
    CHECK(sbx_manifest_parse(&b, sizeof(b), &out) == SBX_E_BITS);
    b = m; b.reserved = 1;
    CHECK(sbx_manifest_parse(&b, sizeof(b), &out) == SBX_E_BITS);
    uint8_t raw[17];                                        /* unaligned blob */
    memcpy(raw + 1, &m, sizeof(m));
    CHECK(sbx_manifest_parse(raw + 1, 16, &out) == 0 && out.request == (DOCS | NET));

    const char *good[] = { "notes", "org-example-notes", "a", "a-b-c9", "0123456789012345678901234567890" };
    const char *bad[] = { "", ".", "..", ".hidden", "a.b", "org.example.notes", "-x", "Notes", "a/b", "../etc", "a b", "path:/x", "caf\xc3\xa9",
                          "01234567890123456789012345678901" };
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) CHECK(sbx_id_ok(good[i]));
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(!sbx_id_ok(bad[i]));
    CHECK(!sbx_id_ok(NULL));
}

static size_t put_note(uint8_t *buf, const char *owner, uint32_t type, const void *desc, uint32_t dlen)
{
    uint32_t h[3] = { (uint32_t)strlen(owner) + 1, dlen, type };
    size_t n = 0;
    memcpy(buf, h, 12); n = 12;
    memset(buf + n, 0, (h[0] + 3) & ~3u); memcpy(buf + n, owner, h[0]); n += (h[0] + 3) & ~3u;
    memset(buf + n, 0, (dlen + 3) & ~3u); memcpy(buf + n, desc, dlen); n += (dlen + 3) & ~3u;
    return n;
}

static void test_notes(void)
{
    struct sbx_manifest a = mk(DOCS, 0), out;
    uint8_t buf[256];
    size_t n = 0;
    n += put_note(buf + n, "GNU", 3, "abcdefgh", 8);        /* somebody else's note */
    n += put_note(buf + n, "c3os", 7, "xyz", 3);            /* another type of ours */
    CHECK(sbx_note_find(buf, n, &out) == SBX_E_NONE);
    size_t before = n;
    n += put_note(buf + n, "c3os", SBX_NOTE_TYPE, &a, sizeof(a));
    CHECK(n - before == SBX_NOTE_SIZE);
    memset(&out, 0xEE, sizeof(out));
    CHECK(sbx_note_find(buf, n, &out) == 0 && out.request == DOCS);
    CHECK(sbx_note_find(NULL, 0, &out) == SBX_E_NONE);
    /* truncated and hostile input: an error or "none", never a read past the end */
    for (size_t cut = 0; cut < n; cut++) {
        uint8_t *exact = malloc(cut ? cut : 1);             /* the sanitizer sees any overrun */
        memcpy(exact, buf, cut);
        CHECK(sbx_note_find(exact, cut, &out) != 0);
        free(exact);
    }
    uint32_t huge[3] = { 0xFFFFFFF0u, 0xFFFFFFF0u, 1 };
    CHECK(sbx_note_find(huge, sizeof(huge), &out) == SBX_E_SIZE);
    uint32_t zero[6] = { 0, 0, 1, 0, 0, 1 };
    CHECK(sbx_note_find(zero, sizeof(zero), &out) == SBX_E_NONE);
    a.version = 9;                                          /* our note, but a format we do not know */
    n = put_note(buf, "c3os", SBX_NOTE_TYPE, &a, sizeof(a));
    CHECK(sbx_note_find(buf, n, &out) == SBX_E_VERSION);
    n = put_note(buf, "c3os", SBX_NOTE_TYPE, &a, 8);
    CHECK(sbx_note_find(buf, n, &out) == SBX_E_SIZE);
}

static void test_table(void)
{
    sbx_core_reset();
    int hs = reg("explorer", "Files", "explorer", 0, 0, true);
    int ha = reg("org-example-notes", "Notes", "notes", DOCS | CLIP, 0, false);
    int hn = sbx_core_register("nomanifest", NULL, NULL, NULL, false);     /* no manifest: may ask for nothing */
    CHECK(hn >= 0 && sbx_core_sandboxed(hn) && sbx_core_check(hn, U, SBX_FILES_DOCUMENTS) == SBX_DENY);
    CHECK(sbx_core_find_cmd("nomanifest") == hn);
    int hl = sbx_core_register("path:/home/ann/tool", "tool", "tool", NULL, false);   /* a loose program */
    CHECK(hl >= 0 && sbx_core_sandboxed(hl));
    CHECK(sbx_core_register("", "x", "x", NULL, false) == SBX_E_ID);
    CHECK(sbx_core_register("bad id", "x", "x", NULL, false) == SBX_E_ID);
    CHECK(sbx_core_register("bad\nid", "x", "x", NULL, false) == SBX_E_ID);
    CHECK(sbx_core_register("ok", "bad\nname", "x", NULL, false) == SBX_E_NAME);
    CHECK(sbx_core_register("0123456789012345678901234567890123456789", "x", "x", NULL, false) == SBX_E_ID);
    struct sbx_manifest badm = mk(1u << 30, 0);
    CHECK(sbx_core_register("ok", "x", "x", &badm, false) == SBX_E_BITS);
    CHECK(hs >= 0 && ha >= 0 && hs != ha);
    CHECK(sbx_core_find("org-example-notes") == ha && sbx_core_find_cmd("notes") == ha && sbx_core_find("nope") == -1);
    CHECK(!sbx_core_sandboxed(hs) && sbx_core_sandboxed(ha));

    /* system apps and the kernel: always allowed, whatever is asked */
    for (int p = 0; p < SBX_COUNT; p++) {
        CHECK(sbx_core_check(SBX_APP_SYSTEM, U, p) == SBX_ALLOW);
        CHECK(sbx_core_check(hs, U, p) == SBX_ALLOW);
    }
    /* installed app: default is "ask" for what it declared, "deny" for the rest */
    CHECK(sbx_core_check(ha, U, SBX_FILES_DOCUMENTS) == SBX_ASK);
    CHECK(sbx_core_check(ha, U, SBX_CLIPBOARD) == SBX_ASK);
    CHECK(sbx_core_check(ha, U, SBX_NETWORK) == SBX_DENY);
    CHECK(sbx_core_check(ha, U, -1) == SBX_DENY && sbx_core_check(ha, U, SBX_COUNT) == SBX_DENY && sbx_core_check(99, U, 0) == SBX_DENY);
    CHECK(sbx_core_check(-2, U, 0) == SBX_DENY);

    CHECK(sbx_core_set(ha, U, SBX_FILES_DOCUMENTS, true) == 0);
    CHECK(sbx_core_check(ha, U, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    CHECK(sbx_core_set(ha, U, SBX_CLIPBOARD, false) == 0);
    CHECK(sbx_core_check(ha, U, SBX_CLIPBOARD) == SBX_DENY);       /* decided: no more asking */
    CHECK(sbx_core_set(ha, U, SBX_NETWORK, true) == -1);           /* not in the manifest: cannot be granted */
    CHECK(sbx_core_check(ha, U, SBX_NETWORK) == SBX_DENY);
    CHECK(sbx_core_set(hs, U, SBX_NETWORK, false) == -1);          /* system apps have no switches */
    CHECK(sbx_core_set(ha, U, 99, true) == -1 && sbx_core_set(77, U, 0, true) == -1);
    CHECK(sbx_core_set(ha, U, SBX_FILES_DOCUMENTS, false) == 0 && sbx_core_check(ha, U, SBX_FILES_DOCUMENTS) == SBX_DENY);
    CHECK(sbx_core_clear(ha, U) == 0 && sbx_core_check(ha, U, SBX_FILES_DOCUMENTS) == SBX_ASK);
    CHECK(sbx_core_clear(hs, U) == -1);

    /* identity cannot be taken over */
    CHECK(reg("explorer", "Files", "explorer", 0, 0, false) == SBX_E_ID);
    CHECK(reg("org-example-notes", "Notes", "notes", DOCS, 0, false) == SBX_E_ID);
    CHECK(!sbx_core_sandboxed(hs));

    struct sbx_app_info info;
    CHECK(sbx_core_info(ha, U, &info) == 0 && !strcmp(info.name, "Notes") && info.request == (DOCS | CLIP) && !info.system && info.installed);
    CHECK(sbx_core_info(hs, U, &info) == 0 && info.system);
    CHECK(sbx_core_info(31, U, &info) == -1);

    CHECK(sbx_core_forget("explorer") == -1);
    CHECK(sbx_core_forget("org-example-notes") == 0 && sbx_core_find("org-example-notes") == -1);

    /* the table is bounded */
    sbx_core_reset();
    int ok = 0;
    for (int i = 0; i < SBX_MAX_APPS + 5; i++) {
        char id[32];
        snprintf(id, sizeof(id), "org-example-app%d", i);
        int r = reg(id, "App", "app", 0, 0, false);
        if (r >= 0) ok++; else CHECK(r == SBX_E_FULL);
    }
    CHECK(ok == SBX_MAX_APPS && sbx_core_count() == SBX_MAX_APPS);
    CHECK(sbx_core_room() == 0);

    /* room for new apps: empty slots and records of programs that are gone, not system or installed apps */
    sbx_core_reset();
    CHECK(sbx_core_room() == SBX_MAX_APPS);
    reg("prefs", NULL, NULL, 0, 0, true);
    int gone = reg("file-0badcafe", NULL, NULL, DOCS, 0, false);
    reg("org-example-kept", "Kept", "kept", 0, 0, false);
    CHECK(sbx_core_room() == SBX_MAX_APPS - 3);
    sbx_core_set(gone, U, SBX_FILES_DOCUMENTS, true);
    CHECK(sbx_core_retire(gone) == 0 && sbx_core_room() == SBX_MAX_APPS - 2);
    /* the system image and every installable package fit, with slots to spare for programs run by path */
    CHECK(SBX_MAX_APPS >= 64 + PKG_MAX_APPS + 16);

    /* a loose program is known while it runs: retired, it is forgotten, or kept as a record if the user decided */
    sbx_core_reset();
    int t = reg("file-1234abcd", NULL, NULL, DOCS, 0, false);
    CHECK(sbx_core_is(t, "file-1234abcd") && !sbx_core_is(t, "file-0000") && !sbx_core_is(-1, "x") && !sbx_core_is(9, ""));
    CHECK(sbx_core_retire(t) == 0 && sbx_core_find("file-1234abcd") < 0 && !sbx_core_is(t, "file-1234abcd"));
    t = reg("file-1234abcd", NULL, NULL, DOCS, 0, false);
    sbx_core_set(t, U, SBX_FILES_DOCUMENTS, true);
    struct sbx_app_info ti;
    CHECK(sbx_core_retire(t) == 0 && sbx_core_info(t, U, &ti) == 0 && !ti.installed && ti.granted == DOCS);
    CHECK(sbx_core_check(t, U, SBX_FILES_DOCUMENTS) == SBX_ALLOW);                 /* nobody runs as a record */
    CHECK(reg("file-1234abcd", NULL, NULL, DOCS, 0, false) == t && sbx_core_check(t, U, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    int sys = reg("prefs", NULL, NULL, 0, 0, true);
    CHECK(sbx_core_retire(sys) == -1 && sbx_core_retire(40) == -1);
    /* a removed app's slot taken by another: the old handle no longer names the old app */
    sbx_core_forget("file-1234abcd");
    CHECK(reg("other", NULL, NULL, ALLF, 0, false) == t && !sbx_core_is(t, "file-1234abcd"));
}

static void test_dirs(void)
{
    char d[64];
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "notes", d, sizeof(d)) == 24 && !strcmp(d, "/home/ann/.appdata/notes"));
    CHECK(sbx_user_dir("/home/ann/", SBX_DIR_DOCUMENTS, NULL, d, sizeof(d)) > 0 && !strcmp(d, "/home/ann/Documents"));
    CHECK(sbx_user_dir("/root", SBX_DIR_DOWNLOADS, NULL, d, sizeof(d)) > 0 && !strcmp(d, "/root/Downloads"));
    CHECK(sbx_user_dir("/root", SBX_DIR_DESKTOP, NULL, d, sizeof(d)) > 0 && !strcmp(d, "/root/Desktop"));
    /* no home, a hostile id or a short buffer: no folder */
    CHECK(sbx_user_dir("/", SBX_DIR_DOCUMENTS, NULL, d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("", SBX_DIR_DOCUMENTS, NULL, d, sizeof(d)) == -1);
    CHECK(sbx_user_dir(NULL, SBX_DIR_DOCUMENTS, NULL, d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("home", SBX_DIR_DOCUMENTS, NULL, d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "../bob", d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "a/b", d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "..", d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "", d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, NULL, d, sizeof(d)) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "notes", d, 24) == -1);
    CHECK(sbx_user_dir("/home/ann", SBX_DIR_OWN, "notes", d, 25) == 24);
    CHECK(sbx_user_dir("/home/ann", 99, NULL, d, sizeof(d)) == -1 && sbx_user_dir("/home/ann", -1, NULL, d, sizeof(d)) == -1);
}

#define DOWN SBX_BIT(SBX_FILES_DOWNLOADS)
#define DESK SBX_BIT(SBX_FILES_DESKTOP)

/* The stand-in for the file system of test_system_paths(): paths that are listed exist */
struct fake_file { const char *path; unsigned uid, mode; };
static int fake_look(void *ctx, const char *path, unsigned *uid, unsigned *mode)
{
    for (const struct fake_file *f = ctx; f->path; f++) {
        if (strcmp(f->path, path)) continue;
        if (f->uid == ~0u) return -1;                       /* cannot tell */
        *uid = f->uid;
        *mode = f->mode;
        return 0;
    }
    return 1;
}

static void test_system_paths(void)
{
    const char *open_paths[] = { "/lib", "/lib/aarch64-linux-gnu/libc.so.6", "/usr/lib/x.so", "/usr/share/zoneinfo/Asia/Tokyo",
                                 "/usr/share/locale/en/x.mo", "/etc/ld.so.cache", "/etc/ld.so.conf", "/etc/ld.so.conf.d",
                                 "/etc/ld.so.conf.d/a.conf", "/etc/localtime",
                                 "/etc/ssl/certs/ca-certificates.crt", "/etc/fonts/fonts.conf", "/usr/share/fonts/truetype/a.ttf",
                                 "/usr/share/fontconfig/conf.avail/a.conf", "/usr/share/glib-2.0/schemas/gschemas.compiled",
                                 "/usr/share/X11/xkb/symbols/us",
                                 "/data/codecs/ffmpeg63/lib", "/data/codecs/ffmpeg63/lib/libavcodec.so.63" };
    const char *other[] = { "/libx", "/usr", "/usr/libexec/x", "/usr/share", "/usr/share/other", "/etc", "/etc/shadow",
                            "/etc/ld.so.preload", "/etc/ld.so.cache/x", "/etc/localtime.old", "/home/ann/lib/x",
                            "/etc/ssl", "/etc/ssl/private/key.pem", "/etc/ssl/certsx", "/etc/resolv.conf", "/etc/fontsx",
                            "/usr/share/glib-2.0", "/usr/share/X11", "/etc/passwd", "/etc/ssh/ssh_host_ed25519_key",
                             "/data/codecs", "/data/codecs/ffmpeg63", "/data/codecs/ffmpeg63/libx/a.so",
                             "/data/apps/webkit/lib/x.so" };
    for (unsigned i = 0; i < sizeof(open_paths) / sizeof(open_paths[0]); i++) CHECK(sbx_system_path(open_paths[i]));
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); i++) CHECK(!sbx_system_path(other[i]));
    CHECK(!sbx_system_path(NULL));

    struct fake_file fs[] = {
        { "/usr", 0, 0755 }, { "/usr/lib", 0, 0755 }, { "/usr/lib/ok.so", 0, 0644 },
        { "/usr/lib/users.so", 1000, 0644 }, { "/usr/lib/group.so", 0, 0664 }, { "/usr/lib/world.so", 0, 0646 },
        { "/usr/lib/open", 0, 0777 }, { "/usr/lib/open/a.so", 0, 0644 },
        { "/usr/lib/theirs", 1000, 0755 }, { "/usr/lib/theirs/a.so", 0, 0644 },
        { "/usr/lib/unknown", ~0u, 0 }, { NULL, 0, 0 },
    };
    CHECK(sbx_system_trusted("/usr/lib/ok.so", fake_look, fs));
    CHECK(sbx_system_trusted("/usr/lib/missing.so", fake_look, fs));
    CHECK(sbx_system_trusted("/lib/missing/deeper.so", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/users.so", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/group.so", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/world.so", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/open/a.so", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/theirs/a.so", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/theirs/missing", fake_look, fs));
    CHECK(!sbx_system_trusted("/usr/lib/unknown", fake_look, fs));
    CHECK(!sbx_system_trusted("usr/lib/ok.so", fake_look, fs));
}

/* An id of 31 characters, the longest a package may have, is also the name the app is run by */
/* The Vulkan loader's driver list: for an app that may use the GPU, installed or run by its path */
static void test_gpu_files(void)
{
    const char *icd = "/usr/share/vulkan/icd.d/virtio_icd.json";
    sbx_core_reset();
    int app = reg("org-example-gl", "GL", "gl", SBX_BIT(SBX_GPU), 0, false);
    int loose = reg("file-1234abcd", NULL, NULL, SBX_BIT(SBX_GPU), 0, false);
    int plain = reg("org-example-plain", "Plain", "plain", DOCS, 0, false);
    CHECK(sbx_core_gpu_file(app, U, icd) && sbx_core_gpu_file(app, U, "/usr/share/vulkan/icd.d"));
    CHECK(sbx_core_gpu_file(loose, U, icd));
    CHECK(!sbx_core_gpu_file(plain, U, icd) && !sbx_core_gpu_file(SBX_APP_NONE, U, icd));
    CHECK(!sbx_core_gpu_file(app, U, "/usr/share/vulkan") && !sbx_core_gpu_file(app, U, "/usr/share/vulkan/icd.dx/a.json"));
    CHECK(!sbx_core_gpu_file(app, U, "/usr/share/vulkan/implicit_layer.d/a.json") && !sbx_core_gpu_file(app, U, NULL));
    CHECK(sbx_core_set(app, U, SBX_GPU, false) == 0);       /* switched off by the user */
    CHECK(!sbx_core_gpu_file(app, U, icd) && sbx_core_gpu_file(app, U + 1, icd));
}

/* /etc/resolv.conf: for an app that declares the network and has not been refused it */
static void test_net_files(void)
{
    const char *conf = "/etc/resolv.conf";
    sbx_core_reset();
    int app = reg("org-example-web", "Web", "web", SBX_BIT(SBX_NETWORK), 0, false);
    int plain = reg("org-example-plain", "Plain", "plain", DOCS, 0, false);
    CHECK(sbx_core_net_file(app, U, conf));                 /* not decided yet: the question comes with the first packet */
    CHECK(!sbx_core_net_file(plain, U, conf) && !sbx_core_net_file(SBX_APP_NONE, U, conf));
    CHECK(!sbx_core_net_file(app, U, "/etc/resolv.conf.bak") && !sbx_core_net_file(app, U, "/etc/hosts"));
    CHECK(!sbx_core_net_file(app, U, NULL));
    CHECK(sbx_core_set(app, U, SBX_NETWORK, true) == 0 && sbx_core_net_file(app, U, conf));
    CHECK(sbx_core_set(app, U, SBX_NETWORK, false) == 0);   /* refused by the user */
    CHECK(!sbx_core_net_file(app, U, conf) && sbx_core_net_file(app, U + 1, conf));
}

/* Hard links and renames around an app's data folder: no file gets a name both inside and outside */
static void test_names_of_files(void)
{
    const char *own = "/home/ann/.appdata/web", *doc = "/home/ann/Documents/x";
    const char *a = "/home/ann/.appdata/web/a", *b = "/home/ann/.appdata/web/d/b", *near = "/home/ann/.appdata/webx/a";
    CHECK(sbx_core_link_ok(a, b, own));
    CHECK(!sbx_core_link_ok(doc, a, own) && !sbx_core_link_ok(a, doc, own) && !sbx_core_link_ok(doc, doc, own));
    CHECK(!sbx_core_link_ok(near, a, own) && !sbx_core_link_ok(a, own, own) && !sbx_core_link_ok(a, b, NULL));
    CHECK(sbx_core_move_ok(a, b, own, false, 2) && sbx_core_move_ok(b, a, own, true, 0));
    CHECK(sbx_core_move_ok(doc, "/home/ann/Downloads/x", own, false, 2));       /* nothing to do with the folder */
    CHECK(!sbx_core_move_ok(doc, a, own, false, 1) && !sbx_core_move_ok(near, a, own, true, 0));
    CHECK(sbx_core_move_ok(a, doc, own, false, 1));
    CHECK(!sbx_core_move_ok(a, doc, own, false, 2) && !sbx_core_move_ok(a, doc, own, true, 0));
    CHECK(!sbx_core_move_ok(own, doc, own, true, 0) && !sbx_core_move_ok(doc, own, own, true, 0));
}

static void test_long_id(void)
{
    sbx_core_reset();
    const char *id = "abcdefghij-abcdefghij-123456789";
    CHECK(strlen(id) == 31);
    int a = reg(id, "Long", NULL, DOCS, 0, false);
    CHECK(a >= 0);
    struct sbx_app_info info;
    CHECK(!sbx_core_info(a, U, &info) && !strcmp(info.id, id) && !strcmp(info.cmd, id));
    CHECK(sbx_core_find(id) == a && sbx_core_find_cmd(id) == a);
    CHECK(sbx_core_set(a, U, SBX_FILES_DOCUMENTS, true) == 0);
    CHECK(sbx_core_check(a, U, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    CHECK(reg("abcdefghij-abcdefghij-1234567890", "Longer", NULL, 0, 0, false) == SBX_E_ID);
}

/* The folders of shared libraries, and jit for their helpers */
static void test_libraries(void)
{
    CHECK(sbx_package_path("/data/apps/webkit", "webkit"));
    CHECK(sbx_package_path("/data/apps/webkit/lib/libwpe.so", "webkit"));
    CHECK(!sbx_package_path("/data/apps/webkit2/lib/x", "webkit"));
    CHECK(!sbx_package_path("/data/apps", "webkit"));
    CHECK(!sbx_package_path("/data/apps/webkit", ""));
    CHECK(!sbx_package_path("/data/webkit/x", "webkit"));

    const char *h = sbx_package_helper("/data/apps/webkit/libexec/WebProcess", "webkit");
    CHECK(h && !strcmp(h, "WebProcess"));
    CHECK(sbx_package_helper("/data/apps/webkit/libexec/a_b-2", "webkit") != NULL);
    CHECK(!sbx_package_helper("/data/apps/webkit/libexec", "webkit"));
    CHECK(!sbx_package_helper("/data/apps/webkit/libexec/", "webkit"));
    CHECK(!sbx_package_helper("/data/apps/webkit/libexec/sub/x", "webkit"));
    CHECK(!sbx_package_helper("/data/apps/webkit/lib/x", "webkit"));
    CHECK(!sbx_package_helper("/data/apps/other/libexec/x", "webkit"));

    const char *app = "app.elf\nwebkit:libexec/WebProcess\nwebkit:libexec/jsc\n";
    const char *lib = "libexec/WebProcess\nlibexec/net\n";
    size_t an = strlen(app), ln = strlen(lib);
    CHECK(sbx_jit_declares(app, an));
    CHECK(sbx_jit_declares("webkit:libexec/jsc\n", 19));
    CHECK(sbx_jit_listed(app, an, "lara", "/data/apps/lara/app.elf"));
    CHECK(!sbx_jit_listed(app, an, "lara", "/data/apps/lara/libexec/WebProcess"));   /* the library's, not its own */
    CHECK(sbx_jit_listed_dep(app, an, lib, ln, "webkit", "/data/apps/webkit/libexec/WebProcess"));
    CHECK(!sbx_jit_listed_dep(app, an, lib, ln, "webkit", "/data/apps/webkit/libexec/jsc"));    /* not offered */
    CHECK(!sbx_jit_listed_dep(app, an, lib, ln, "webkit", "/data/apps/webkit/libexec/net"));    /* not asked for */
    CHECK(!sbx_jit_listed_dep(app, an, lib, ln, "other", "/data/apps/other/libexec/WebProcess"));
    CHECK(!sbx_jit_listed_dep(app, an, lib, ln, "webkit", "/data/apps/lara/libexec/WebProcess"));
    CHECK(!sbx_jit_listed_dep(app, an, "junk\n", 5, "webkit", "/data/apps/webkit/libexec/WebProcess"));
    CHECK(!sbx_jit_declares("Web:libexec/x\n", 14));
    CHECK(!sbx_jit_declares(":libexec/x\n", 11));
    CHECK(!sbx_jit_declares("webkit:app.elf\n", 15));
    CHECK(!sbx_jit_declares("webkit:libexec/a:b\n", 19));
    CHECK(!sbx_jit_declares("webkit:libexec/../x\n", 20));
    CHECK(sbx_jit_declares("webkit:libexec/WPE_Web-1\nlibexec/WPEWebProcess\n", 47));
    CHECK(!sbx_jit_declares("libexec/_x\n", 11) && !sbx_jit_declares("libexec/a.b\n", 12));
}

/* The quick way of open and stat uses a path only where sbx_core_path() answers SBX_PATH_OK, that is where
 * perm_check_path() would allow it without a question (kernel/sandbox.c: both take path_need()). Here: what is
 * closed, what would be asked and what was taken back never answer OK. Restriction levels are applied before a
 * system call's handler runs (proc/restrict.c). */
static void test_answer_without_asking(void)
{
    static const char *const closed[] = { "/etc/shadow", "/etc/passwd", "/home/ann/.ssh/key", "/home/ann/.trash/x",
        "/data/keyapp/v", "/home/ann/.appdata/org-example-other/f", "/home/bob/.appdata/org-example-notes/f" };
    static const struct { const char *path; bool write; } asked[] = {
        { "/home/ann/Documents/a", false }, { "/home/ann/Documents/a", true }, { "/home/ann/other", false } };
    const char *home = "/home/ann";
    sbx_core_reset();
    int a = reg("org-example-notes", "Notes", "notes", DOCS | ALLF, 0, false);
    for (unsigned i = 0; i < sizeof(asked) / sizeof(asked[0]); i++)
        CHECK(sbx_core_path(a, U, asked[i].path, home, asked[i].write) != SBX_PATH_OK);
    CHECK(sbx_core_set(a, U, SBX_FILES_ALL, true) == 0);
    for (unsigned i = 0; i < sizeof(closed) / sizeof(closed[0]); i++) {
        CHECK(sbx_core_path(a, U, closed[i], home, false) == SBX_PATH_NEVER);
        CHECK(sbx_core_path(a, U, closed[i], home, true) == SBX_PATH_NEVER);
    }
    CHECK(sbx_core_path(a, U, "/home/ann/other", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/usr/x", home, true) == SBX_PATH_NEVER);         /* reading only, whatever was granted */
    CHECK(sbx_core_set(a, U, SBX_FILES_ALL, false) == 0);                       /* taken back */
    CHECK(sbx_core_path(a, U, "/home/ann/other", home, false) != SBX_PATH_OK);
    CHECK(sbx_core_path(a, U + 1, "/home/ann/other", home, false) != SBX_PATH_OK);  /* a grant is a user's */
}

/* The folders that may be stat()ed although they cannot be opened: those above the app's own two folders */
static void test_ancestors(void)
{
    sbx_core_reset();
    int a = reg("org-example-notes", "Notes", "notes", 0, 0, false);
    const char *home = "/home/ann";
    static const char *const yes[] = { "/", "/home", "/home/ann", "/home/ann/.appdata", "/data", "/data/apps" };
    static const char *const no[] = { "/home/bob", "/home/an", "/home/ann/Documents", "/home/ann/.ssh",
        "/home/ann/.trash", "/home/ann/.appdata/org-example-other", "/home/ann/.appdata/org-example-notes",
        "/home/ann/.appdata/org-example-notes/db", "/home/ann/.app", "/data/apps/org-example-notes",
        "/data/apps/org-example-other", "/data/keyapp", "/data/codecs", "/etc", "/var", "/dat", "home" };
    for (unsigned i = 0; i < sizeof(yes) / sizeof(yes[0]); i++) CHECK(sbx_core_ancestor(a, yes[i], home));
    for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) CHECK(!sbx_core_ancestor(a, no[i], home));
    /* it opens nothing: the same folders still need a permission or are closed */
    for (unsigned i = 0; i < sizeof(yes) / sizeof(yes[0]); i++)
        CHECK(sbx_core_path(a, U, yes[i], home, false) != SBX_PATH_OK);
    CHECK(!sbx_core_ancestor(a, "/home", "/") && !sbx_core_ancestor(a, "/home", NULL));   /* nobody's home */
    CHECK(sbx_core_ancestor(a, "/data", NULL));
    CHECK(!sbx_core_ancestor(55, "/", home));
}

static void test_paths(void)
{
    sbx_core_reset();
    int a = reg("org-example-notes", "Notes", "notes", DOCS | DOWN | ALLF, 0, false);
    int o = reg("org-example-other", "Other", "other", ALLF, 0, false);
    int s = reg("explorer", "Files", "explorer", 0, 0, true);
    int l = sbx_core_register("path:/home/ann/tool", "tool", "tool", NULL, false);
    CHECK(l >= 0);
    const char *home = "/home/ann";

    CHECK(sbx_core_path(SBX_APP_SYSTEM, U, "/etc/shadow", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(s, U, "/etc/shadow", home, true) == SBX_PATH_OK);

    /* own data folder of this user: always. Other apps, other users, look-alike names: not */
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/org-example-notes", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/org-example-notes/db/x.txt", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/org-example-notes2/x", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/org-example-other/x", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/bob/.appdata/org-example-notes/x", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/bob/.appdata/org-example-notes/x", "/home/bob", false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/.appdata/org-example-notes/x", "/", true) == SBX_PATH_NEVER);
    /* own program folder: read only */
    CHECK(sbx_core_path(a, U, "/data/apps/org-example-notes/app.elf", home, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/data/apps/org-example-notes/app.elf", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/data/apps/org-example-other/app.elf", home, false) == SBX_FILES_ALL);
    /* an identity that is not a folder name owns no folder */
    CHECK(sbx_core_path(l, U, "/home/ann/.appdata/path:/home/ann/tool/x", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(l, U, "/data/apps/path:/home/ann/tool", home, false) == SBX_FILES_ALL);

    /* virtual trees */
    CHECK(sbx_core_path(a, U, "/proc/meminfo", home, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/proc/meminfo", home, true) == SBX_PATH_NEVER);         /* writing: only in the home folder */
    CHECK(sbx_core_path(a, U, "/dev/null", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/bin", home, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/system/apps/explorer", home, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/system/apps/explorer", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/procfoo", home, false) == SBX_FILES_ALL);

    /* the three folders: each its own permission if declared, otherwise Full Disk; the rest of home: Full Disk */
    CHECK(sbx_core_path(a, U, "/home/ann/Documents/a.txt", home, false) == SBX_FILES_DOCUMENTS);
    CHECK(sbx_core_path(a, U, "/home/ann/Documents", home, false) == SBX_FILES_DOCUMENTS);
    CHECK(sbx_core_path(a, U, "/home/ann/Downloads/a.zip", home, true) == SBX_FILES_DOWNLOADS);
    CHECK(sbx_core_path(a, U, "/home/ann/Desktop/a.txt", home, false) == SBX_FILES_ALL);       /* not declared */
    CHECK(sbx_core_path(a, U, "/home/ann/Documents2/a.txt", home, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/home/ann/a.txt", home, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/home/ann", home, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/home/ann/.ssh/id", home, false) == SBX_PATH_NEVER);     /* hidden entries of the home folder */
    CHECK(sbx_core_path(a, U, "/home/bob/Documents/a.txt", home, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(o, U, "/home/ann/Documents/a.txt", home, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/var/log/x", home, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/", home, false) == SBX_FILES_ALL);
    /* a home of "/" or none must not turn a folder permission into something else */
    CHECK(sbx_core_path(a, U, "/Documents/x", "/", false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/Documents/x", "", false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "/Documents/x", NULL, false) == SBX_FILES_ALL);
    CHECK(sbx_core_path(a, U, "relative/path", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, NULL, home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(55, U, "/home/ann/a", home, false) == SBX_PATH_NEVER);

    sbx_core_set(a, U, SBX_FILES_DOCUMENTS, true);
    CHECK(sbx_core_path(a, U, "/home/ann/Documents/a.txt", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/ann/Downloads/a.zip", home, true) == SBX_FILES_DOWNLOADS);   /* one folder does not open another */
    CHECK(sbx_core_path(a, U, "/var/log/x", home, false) == SBX_FILES_ALL);
    sbx_core_set(a, U, SBX_FILES_DOCUMENTS, false);
    CHECK(sbx_core_path(a, U, "/home/ann/Documents/a.txt", home, true) == SBX_FILES_DOCUMENTS);   /* core_check then says deny */
    sbx_core_set(a, U, SBX_FILES_ALL, true);
    CHECK(sbx_core_path(a, U, "/var/log/x", home, false) == SBX_PATH_OK);

    /* what All files does not open */
    const char *never_read[] = { "/etc/passwd", "/etc/shadow", "/etc/group", "/etc/settings.conf", "/etc/settings.conf.new",
                                 "/etc/ssh/ssh_host_ed25519_key", "/etc/inittab", "/etc/rc", "/etc/crontab", "/etc/profile", "/etc",
                                 "/home/ann/.ssh/authorized_keys", "/home/ann/.ssh", "/home/ann/.apps/tool/app.elf", "/home/ann/.profile" };
    for (unsigned i = 0; i < sizeof(never_read) / sizeof(never_read[0]); i++) {
        CHECK(sbx_core_path(a, U, never_read[i], home, false) == SBX_PATH_NEVER);
        CHECK(sbx_core_path(a, U, never_read[i], home, true) == SBX_PATH_NEVER);
    }
    CHECK(sbx_core_path(a, U, "/etc/timezone", home, false) == SBX_PATH_OK && sbx_core_path(a, U, "/etc/hostname", home, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/etc/timezone", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/etcetera/x", home, false) == SBX_PATH_OK);
    /* writing: the user's home folder and other volumes, nowhere else */
    const char *never_write[] = { "/var/log/x", "/data/x", "/data", "/bin/x", "/tmp/x", "/x", "/home/bob/a.txt", "/home/x", "/root/a.txt", "/home" };
    for (unsigned i = 0; i < sizeof(never_write) / sizeof(never_write[0]); i++)
        CHECK(sbx_core_path(a, U, never_write[i], home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/notes.txt", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/ann/src/a/b.c", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/ann/Documents/.hidden", home, true) == SBX_PATH_OK);          /* hidden only at the top of home */
    CHECK(sbx_core_path(a, U, "/mnt/usb/a.txt", home, true) == SBX_PATH_OK && sbx_core_path(a, U, "/media/card/a.txt", home, true) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/bob/a.txt", home, false) == SBX_PATH_OK);                      /* reading other homes: the Unix bits decide */
    CHECK(sbx_core_path(a, U, "/x", "/", true) == SBX_PATH_NEVER && sbx_core_path(a, U, "/x", NULL, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/Documents/a.txt", home, true) == SBX_PATH_OK);           /* Full Disk covers the folders */
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/org-example-other/x", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/bob/.appdata/org-example-notes/x", home, false) == SBX_PATH_NEVER);   /* another user's, even with the whole disk */
    CHECK(sbx_core_path(a, U, "/home/ann/x/.appdatax/y", home, false) == SBX_PATH_OK);                       /* only the folder of that exact name */
    CHECK(sbx_core_path(a, U, "/data/apps/org-example-other/app.elf", home, true) == SBX_PATH_NEVER);     /* programs are never writable */
    CHECK(sbx_core_path(a, U, "/data/apps", home, true) == SBX_PATH_NEVER);

    /* the Trash is closed even with Full Disk Access: read, list and write, of any user, on any volume */
    CHECK(sbx_core_path(a, U, "/home/ann/.trash", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.trash/files/a.txt", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.trash/info/a.txt.trashinfo", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/bob/.trash/files/a.txt", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/mnt/usb/.Trash-1000", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/mnt/usb/.Trash-1000/files/x", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/mnt/usb/.Trash-0/files/x", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/x/.trashcan/x", home, false) == SBX_PATH_OK);        /* only that exact name */
    CHECK(sbx_core_path(a, U, "/home/ann/Documents/.trash-notes.txt", home, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, "/home/ann/my.Trash-1/x", home, false) == SBX_PATH_OK);       /* a whole component, from its start */

    /* the grant store is closed even with Full Disk Access */
    CHECK(sbx_core_path(a, U, SBX_STORE_PATH, home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, SBX_STORE_PATH ".new", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(s, U, SBX_STORE_PATH, home, true) == SBX_PATH_OK);
    /* ... and so is the keychain vault */
    CHECK(sbx_core_path(a, U, "/data/keyapp", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/data/keyapp/vault.db", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/data/keyapp/vault.db", home, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(o, U, "/data/keyapp/vault.db", home, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/data/keyapps/x", home, false) == SBX_PATH_OK);       /* another folder; Full Disk is granted here */
    CHECK(sbx_core_path(s, U, "/data/keyapp/vault.db", home, true) == SBX_PATH_OK);

    /* a new start with a smaller manifest drops what is no longer asked for */
    struct sbx_manifest smaller = mk(DOCS, 0);
    struct sbx_app_info info;
    CHECK(sbx_core_refresh(a, &smaller) == 0 && sbx_core_info(a, U, &info) == 0 && info.request == DOCS && info.granted == 0);
    CHECK(sbx_core_check(a, U, SBX_FILES_ALL) == SBX_DENY && sbx_core_check(a, U, SBX_FILES_DOCUMENTS) == SBX_DENY);
    CHECK(sbx_core_refresh(a, NULL) == 0 && sbx_core_info(a, U, &info) == 0 && info.request == 0 && info.decided == 0);
    CHECK(sbx_core_refresh(77, &smaller) == -1);
}

static void test_store(void)
{
    uint8_t buf[SBX_STORE_MAX], copy[SBX_STORE_MAX];
    sbx_core_reset();
#define REG_NOTES() reg("org-example-notes", "Notes", "notes", DOCS | CLIP | NET, 0, false)
#define REG_OTHER() reg("org-example-other", "Other", "other", ALLF, 0, false)
#define REG_FILES() reg("explorer", "Files", "explorer", 0, 0, true)
    int a = REG_NOTES(), o = REG_OTHER();
    REG_FILES();

    size_t n = sbx_core_save(buf, sizeof(buf));
    CHECK(n == 16);                                         /* nothing decided: header only */
    sbx_core_set(a, U, SBX_FILES_DOCUMENTS, true);
    sbx_core_set(a, U, SBX_CLIPBOARD, false);
    sbx_core_set(o, U, SBX_FILES_ALL, true);
    n = sbx_core_save(buf, sizeof(buf));
    CHECK(n == 16 + 2 * 48);
    CHECK(sbx_core_save(copy, 40) == 0);                    /* too small a buffer */

    /* a fresh boot: same apps, grants come back */
    sbx_core_reset();
    a = REG_NOTES(); o = REG_OTHER();
    CHECK(sbx_core_check(a, U, SBX_FILES_DOCUMENTS) == SBX_ASK);
    CHECK(sbx_core_load(buf, n) == 2);
    CHECK(sbx_core_check(a, U, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    CHECK(sbx_core_check(a, U, SBX_CLIPBOARD) == SBX_DENY);
    CHECK(sbx_core_check(a, U, SBX_NETWORK) == SBX_ASK);
    CHECK(sbx_core_check(o, U, SBX_FILES_ALL) == SBX_ALLOW);
    memcpy(copy, buf, n);
    CHECK(sbx_core_save(copy, sizeof(copy)) == n && !memcmp(copy, buf, n));    /* stable round trip */

    /* every single-bit error and every truncation is detected, and a rejected file changes nothing */
    sbx_core_reset();
    a = REG_NOTES();
    int accepted = 0;
    for (size_t i = 0; i < n * 8; i++) {
        memcpy(copy, buf, n);
        copy[i / 8] ^= (uint8_t)(1u << (i % 8));
        if (sbx_core_load(copy, n) >= 0) accepted++;
    }
    CHECK(accepted == 0);
    for (size_t cut = 0; cut < n; cut++) if (sbx_core_load(buf, cut) >= 0) accepted++;
    CHECK(accepted == 0);
    CHECK(sbx_core_load(NULL, 0) == -1);
    CHECK(sbx_core_check(a, U, SBX_FILES_DOCUMENTS) == SBX_ASK && sbx_core_count() == 1);
    CHECK(n == 16 + 2 * 48);

    /* random garbage */
    srand(12345);
    for (int t = 0; t < 2000; t++) {
        size_t len = (size_t)(rand() % (int)sizeof(copy));
        for (size_t i = 0; i < len; i++) copy[i] = (uint8_t)rand();
        if (t & 1) memcpy(copy, "C3PG\1\0", len < 6 ? len : 6);
        if (sbx_core_load(copy, len) >= 0) accepted++;
    }
    CHECK(accepted == 0);

    /* a record for an app that is installed later keeps its grants; grants shrink with the manifest */
    sbx_core_reset();
    CHECK(sbx_core_load(buf, n) == 2);
    struct sbx_app_info info;
    CHECK(sbx_core_info(sbx_core_find("org-example-notes"), U, &info) == 0 && !info.installed);
    CHECK(sbx_core_find_cmd("notes") == -1);
    a = reg("org-example-notes", "Notes", "notes", CLIP | NET, 0, false);          /* an update dropped Documents */
    CHECK(a >= 0 && sbx_core_check(a, U, SBX_CLIPBOARD) == SBX_DENY && sbx_core_check(a, U, SBX_FILES_DOCUMENTS) == SBX_DENY);
    CHECK(sbx_core_info(a, U, &info) == 0 && info.granted == 0 && info.decided == CLIP);

    /* a saved record never gives a system app's name to an outsider, nor limits a system app */
    sbx_core_reset();
    int e = reg("explorer", "Files", "explorer", ALLF, 0, false);
    sbx_core_set(e, U, SBX_FILES_ALL, false);
    n = sbx_core_save(buf, sizeof(buf));
    sbx_core_reset();
    int s = REG_FILES();
    CHECK(sbx_core_load(buf, n) == 0);
    CHECK(sbx_core_check(s, U, SBX_FILES_ALL) == SBX_ALLOW);

    CHECK(sbx_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u);
}

static void test_names(void)
{
    for (int p = 0; p < SBX_COUNT; p++) {
        const struct sbx_desc *d = sbx_describe(p);
        CHECK(d && d->key && d->title && d->detail && sbx_by_key(d->key) == p);
    }
    CHECK(sbx_describe(-1) == NULL && sbx_describe(SBX_COUNT) == NULL && sbx_by_key("nope") == -1);
    /* Settings shows a switch only for a live permission. The socket calls ask for this one, so a user who
     * answered Deny needs the switch to change that answer. */
    CHECK(sbx_describe(SBX_NETWORK)->live);
}

static void test_contacts(void)
{
    sbx_core_reset();
    int a = reg("mail", "Mail", NULL, SBX_BIT(SBX_CONTACTS) | ALLF, 0, false);
    int b = reg("other", "Other", NULL, ALLF, 0, false);
    const char *h = "/home/ann", *dir = "/home/ann/.appdata/contacts", *one = "/home/ann/.appdata/contacts/1.vcf";
    CHECK(sbx_core_set(a, U, SBX_FILES_ALL, true) == 0 && sbx_core_set(b, U, SBX_FILES_ALL, true) == 0);
    CHECK(sbx_core_path(a, U, one, h, false) == SBX_CONTACTS);              /* asked; "All files" does not give it */
    CHECK(sbx_core_path(b, U, one, h, false) == SBX_PATH_NEVER);            /* not declared: not even asked */
    CHECK(sbx_core_set(a, U, SBX_CONTACTS, true) == 0);
    CHECK(sbx_core_path(a, U, dir, h, false) == SBX_PATH_OK && sbx_core_path(a, U, one, h, false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, U, one, h, true) == SBX_PATH_NEVER && sbx_core_path(a, U, dir, h, true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata", h, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/contacts-old/1.vcf", h, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/contacts/sub/1.vcf", h, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/bob/.appdata/contacts/1.vcf", h, false) == SBX_PATH_NEVER);
    CHECK(sbx_core_set(a, U, SBX_CONTACTS, false) == 0);                     /* taken back in Settings */
    CHECK(sbx_core_path(a, U, one, h, false) == SBX_CONTACTS && sbx_core_check(a, U, SBX_CONTACTS) == SBX_DENY);
    CHECK(sbx_core_drop_closed("mail", one, h));
}

/* grants are per user */
static int changes;
static char last_change[64];
static int reports;                         /* calls of the listener: one per (user, app) whose grants changed */
static void on_change(const char *id, int uid, uint32_t was, uint32_t now)
{
    reports++;
    for (int perm = 0; perm < SBX_COUNT; perm++) {          /* counted per permission, as the kernel passes them on */
        if (!((was ^ now) & SBX_BIT(perm))) continue;
        changes++;
        snprintf(last_change, sizeof(last_change), "%s %d %d %d", id, uid, perm, (now & SBX_BIT(perm)) != 0);
    }
}

static void test_users(void)
{
    struct sbx_app_info ia, ib;
    uint8_t buf[SBX_STORE_MAX];
    sbx_core_reset();
    sbx_core_on_change(on_change);
    int a = reg("notes", "Notes", NULL, DOCS | CLIP, 0, false);
    enum { ANN = 1000, BOB = 1001 };

    /* user A grants Documents: user B is still not asked */
    changes = 0;
    CHECK(sbx_core_set(a, ANN, SBX_FILES_DOCUMENTS, true) == 0);
    CHECK(changes == 1 && !strcmp(last_change, "notes 1000 0 1"));
    CHECK(sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    CHECK(sbx_core_check(a, BOB, SBX_FILES_DOCUMENTS) == SBX_ASK);
    CHECK(sbx_core_check(a, 0, SBX_FILES_DOCUMENTS) == SBX_ASK);            /* root is a user like any other here */
    CHECK(sbx_core_path(a, ANN, "/home/ann/Documents/x", "/home/ann", false) == SBX_PATH_OK);
    CHECK(sbx_core_path(a, BOB, "/home/bob/Documents/x", "/home/bob", false) == SBX_FILES_DOCUMENTS);
    CHECK(sbx_core_set(a, BOB, SBX_FILES_DOCUMENTS, false) == 0 && changes == 1);   /* a refusal allows nothing new */
    CHECK(sbx_core_check(a, BOB, SBX_FILES_DOCUMENTS) == SBX_DENY && sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    CHECK(sbx_core_info(a, ANN, &ia) == 0 && sbx_core_info(a, BOB, &ib) == 0);
    CHECK(ia.granted == DOCS && ia.decided == DOCS && ib.granted == 0 && ib.decided == DOCS);
    CHECK(sbx_core_set(a, -1, SBX_FILES_DOCUMENTS, true) == -1 && sbx_core_set(a, 70000, SBX_FILES_DOCUMENTS, true) == -1);
    CHECK(sbx_core_set(a, ANN, SBX_NETWORK, true) == -1);                    /* only what the manifest declares */

    /* the store keeps the user of every record */
    size_t n = sbx_core_save(buf, sizeof(buf));
    CHECK(n == 16 + 2 * 48);
    sbx_core_reset();
    a = reg("notes", "Notes", NULL, DOCS | CLIP, 0, false);
    changes = 0;
    CHECK(sbx_core_load(buf, n) == 2 && changes == 0);
    CHECK(sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ALLOW && sbx_core_check(a, BOB, SBX_FILES_DOCUMENTS) == SBX_DENY);
    CHECK(sbx_core_check(a, 1002, SBX_FILES_DOCUMENTS) == SBX_ASK);

    /* a version 1 file (grants for all users) is ignored, not guessed at */
    uint8_t v1[16 + 48];
    memcpy(v1, buf, sizeof(v1));
    v1[4] = 1;
    CHECK(sbx_core_load(v1, sizeof(v1)) == -1);

    /* reset is per user; an upgrade that asks for less drops the grant of every user and says so */
    sbx_core_set(a, BOB, SBX_CLIPBOARD, true);
    CHECK(sbx_core_clear(a, BOB) == 0 && sbx_core_check(a, BOB, SBX_CLIPBOARD) == SBX_ASK);
    CHECK(sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    sbx_core_set(a, BOB, SBX_FILES_DOCUMENTS, true);
    struct sbx_manifest less = mk(CLIP, 0);
    changes = 0;
    CHECK(sbx_core_refresh(a, &less) == 0 && changes == 2);
    CHECK(sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_DENY && sbx_core_check(a, BOB, SBX_FILES_DOCUMENTS) == SBX_DENY);
    struct sbx_manifest more = mk(DOCS | CLIP, 0);
    sbx_core_refresh(a, &more);
    CHECK(sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ASK);          /* asking for it again later starts over */

    /* removal forgets every user's grants and tells the watchers */
    sbx_core_set(a, ANN, SBX_CLIPBOARD, true);
    sbx_core_set(a, BOB, SBX_CLIPBOARD, true);
    changes = 0;
    CHECK(sbx_core_forget("notes") == 0 && changes == 2 && !strcmp(last_change + 11, "3 0"));
    CHECK(sbx_core_save(buf, sizeof(buf)) == 16);
    a = reg("notes", "Notes", NULL, DOCS | CLIP, 0, false);
    CHECK(sbx_core_check(a, ANN, SBX_CLIPBOARD) == SBX_ASK);

    /* one answer back to "ask": only that permission, only that user; a lost grant is reported */
    sbx_core_set(a, ANN, SBX_FILES_DOCUMENTS, true);
    sbx_core_set(a, ANN, SBX_CLIPBOARD, true);
    sbx_core_set(a, BOB, SBX_CLIPBOARD, false);
    changes = 0;
    CHECK(sbx_core_unset(a, ANN, SBX_CLIPBOARD) == 0 && changes == 1 && !strcmp(last_change, "notes 1000 3 0"));
    CHECK(sbx_core_check(a, ANN, SBX_CLIPBOARD) == SBX_ASK && sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    CHECK(sbx_core_unset(a, BOB, SBX_CLIPBOARD) == 0 && changes == 1);       /* a refusal taken back: nothing was lost */
    CHECK(sbx_core_check(a, BOB, SBX_CLIPBOARD) == SBX_ASK);
    CHECK(sbx_core_unset(a, 1002, SBX_CLIPBOARD) == 0 && sbx_core_unset(a, ANN, SBX_COUNT) == -1 && sbx_core_unset(60, ANN, 0) == -1);

    /* reset everything for one user: all apps, nobody else */
    int b2 = reg("paint", "Paint", NULL, DOCS, 0, false);
    sbx_core_set(b2, ANN, SBX_FILES_DOCUMENTS, true);
    sbx_core_set(b2, BOB, SBX_FILES_DOCUMENTS, true);
    changes = 0;
    sbx_core_clear_user(ANN);
    CHECK(changes == 2);                                                        /* notes/documents and paint/documents */
    CHECK(sbx_core_check(a, ANN, SBX_FILES_DOCUMENTS) == SBX_ASK && sbx_core_check(b2, ANN, SBX_FILES_DOCUMENTS) == SBX_ASK);
    CHECK(sbx_core_check(b2, BOB, SBX_FILES_DOCUMENTS) == SBX_ALLOW);
    sbx_core_clear_user(BOB);
    sbx_core_forget("paint");

    /* a listener with little room: the operation stops, is called again, and no change goes unreported */
    int c3 = reg("mail", "Mail", NULL, DOCS | CLIP, 0, false);
    for (int u = 0; u < 5; u++) { sbx_core_set(a, 3000 + u, SBX_CLIPBOARD, true); sbx_core_set(c3, 3000 + u, SBX_FILES_DOCUMENTS, true); }
    sbx_core_set(a, 4000, SBX_CLIPBOARD, false);                             /* a refusal: removing it is no report */
    reports = changes = 0;
    int rounds = 0, r2;
    do { sbx_core_change_room(2); r2 = sbx_core_forget("notes"); rounds++; } while (r2 == SBX_E_AGAIN);
    CHECK(r2 == 0 && rounds == 3 && reports == 5 && changes == 5 && sbx_core_find("notes") < 0);
    sbx_core_change_room(0);
    CHECK(sbx_core_set(c3, 3000, SBX_CLIPBOARD, true) == SBX_E_AGAIN && sbx_core_check(c3, 3000, SBX_CLIPBOARD) == SBX_ASK);
    CHECK(sbx_core_set(c3, 3000, SBX_FILES_DOCUMENTS, true) == 0);           /* nothing changes: needs no room */
    struct sbx_manifest none = mk(0, 0);
    reports = 0; rounds = 0;
    do { sbx_core_change_room(3); r2 = sbx_core_refresh(c3, &none); rounds++; } while (r2 == SBX_E_AGAIN);
    CHECK(r2 == 0 && rounds == 2 && reports == 5 && sbx_core_check(c3, 3004, SBX_FILES_DOCUMENTS) == SBX_DENY);
    struct sbx_manifest again = mk(DOCS | CLIP, 0);
    sbx_core_change_room(-1);
    sbx_core_refresh(c3, &again);
    for (int u = 0; u < 5; u++) sbx_core_set(c3, 3000 + u, SBX_CLIPBOARD, true);
    sbx_core_set(c3, 3001, SBX_FILES_DOCUMENTS, true);
    reports = 0; rounds = 0;
    do { sbx_core_change_room(1); r2 = sbx_core_clear_user(3001); rounds++; } while (r2 == SBX_E_AGAIN);
    CHECK(r2 == 0 && rounds == 1 && reports == 1);                           /* one user, one app: one report */
    reports = 0; rounds = 0;
    for (int u = 0; u < 5; u++) {
        do { sbx_core_change_room(1); r2 = sbx_core_clear_user(3000 + u); } while (r2 == SBX_E_AGAIN);
    }
    CHECK(reports == 4 && sbx_core_check(c3, 3000, SBX_CLIPBOARD) == SBX_ASK);
    sbx_core_change_room(-1);
    sbx_core_forget("mail");
    a = reg("notes", "Notes", NULL, DOCS | CLIP, 0, false);

    /* the store image is the same whether made in one step or from a snapshot */
    sbx_core_set(a, ANN, SBX_CLIPBOARD, true);
    static struct sbx_store_rec recs[SBX_MAX_GRANTS];
    static uint8_t img1[SBX_STORE_MAX], img2[SBX_STORE_MAX];
    size_t cnt = sbx_core_snapshot(recs, SBX_MAX_GRANTS);
    size_t l1 = sbx_core_save(img1, sizeof(img1)), l2 = sbx_core_format(recs, cnt, img2, sizeof(img2));
    CHECK(cnt == 1 && l1 == l2 && l1 == 16 + 48 && !memcmp(img1, img2, l1) && sbx_core_format(recs, cnt, img2, 60) == 0);
    sbx_core_clear(a, ANN);

    /* no room for another (user, app) pair: the permission stays undecided, which denies */
    for (int u = 0; u < SBX_MAX_GRANTS; u++) CHECK(sbx_core_set(a, 2000 + u, SBX_CLIPBOARD, true) == 0);
    CHECK(sbx_core_set(a, 5000, SBX_CLIPBOARD, true) == -1 && sbx_core_check(a, 5000, SBX_CLIPBOARD) == SBX_ASK);
    CHECK(sbx_core_save(buf, sizeof(buf)) == 16 + SBX_MAX_GRANTS * 48);
    sbx_core_on_change(NULL);
}

/* app origin and restricted permissions */
static void test_origin(void)
{
    struct sbx_app_info info;
    const uint32_t SCR = SBX_BIT(SBX_SCREEN), INP = SBX_BIT(SBX_INPUT), LIS = SBX_BIT(SBX_NET_LISTEN), DEV = SBX_BIT(SBX_DEV_INSTALL);
    sbx_core_reset();
    CHECK(SBX_RESTRICTED == (INP | DEV));                 /* net-listen (LAN only) and screen: third parties may ask */
    CHECK(APP_ORIGIN_THIRD_PARTY == 0 && APP_ORIGIN_FIRST_PARTY == 1 && APP_ORIGIN_SYSTEM == 2);
    int sys = reg("prefs", NULL, NULL, 0, 0, true);
    int third = reg("grabber", NULL, NULL, DOCS | SCR | INP | LIS | DEV, 0, false);
    int first = reg("agent", NULL, NULL, SCR | INP | LIS, 0, false);
    int loose = reg("file-1234abcd", NULL, NULL, SCR, 0, false);

    /* origin: from facts only; unknown is third party */
    CHECK(sbx_core_origin(sys) == APP_ORIGIN_SYSTEM);
    CHECK(sbx_core_origin(third) == APP_ORIGIN_THIRD_PARTY && sbx_core_origin(first) == APP_ORIGIN_THIRD_PARTY);
    CHECK(sbx_core_origin(-1) == APP_ORIGIN_THIRD_PARTY && sbx_core_origin(SBX_APP_NONE) == APP_ORIGIN_THIRD_PARTY && sbx_core_origin(50) == APP_ORIGIN_THIRD_PARTY);
    sbx_core_trust(first, true);
    CHECK(sbx_core_origin(first) == APP_ORIGIN_FIRST_PARTY);
    sbx_core_trust(sys, false);
    CHECK(sbx_core_origin(sys) == APP_ORIGIN_SYSTEM);                       /* the system image cannot be demoted or promoted */

    /* third party: restricted permissions are refused whatever the manifest says, and never asked about */
    for (int p = 0; p < SBX_COUNT; p++) {
        if (!(SBX_RESTRICTED & SBX_BIT(p))) continue;
        CHECK(sbx_core_check(third, U, p) == SBX_DENY);
        CHECK(sbx_core_set(third, U, p, true) == -1 && sbx_core_check(third, U, p) == SBX_DENY);
    }
    CHECK(sbx_core_check(third, U, SBX_FILES_DOCUMENTS) == SBX_ASK);          /* its ordinary permissions work as usual */
    CHECK(sbx_core_info(third, U, &info) == 0 && info.request == (DOCS | SCR | LIS) && info.origin == APP_ORIGIN_THIRD_PARTY);
    CHECK(sbx_core_check(third, U, SBX_NET_LISTEN) == SBX_ASK);
    CHECK(sbx_core_check(loose, U, SBX_SCREEN) == SBX_ASK);                  /* asked about like the rest */

    /* first party: only what its manifest declares */
    CHECK(sbx_core_check(first, U, SBX_INPUT) == SBX_ASK && sbx_core_set(first, U, SBX_INPUT, true) == 0);
    CHECK(sbx_core_check(first, U, SBX_INPUT) == SBX_ALLOW);
    CHECK(sbx_core_check(first, U, SBX_DEV_INSTALL) == SBX_DENY && sbx_core_set(first, U, SBX_DEV_INSTALL, true) == -1);
    CHECK(sbx_core_info(first, U, &info) == 0 && info.request == (SCR | INP | LIS) && info.origin == APP_ORIGIN_FIRST_PARTY);

    /* a loose program or a record can never be first party */
    sbx_core_trust(loose, true);
    sbx_core_retire(loose);
    CHECK(sbx_core_origin(sbx_core_find("file-1234abcd")) == APP_ORIGIN_THIRD_PARTY);

    /* a restricted grant in the store is not honoured for a third party (a tampered or stale file) */
    uint8_t buf[SBX_STORE_MAX];
    size_t n = sbx_core_save(buf, sizeof(buf));
    sbx_core_reset();
    first = reg("agent", NULL, NULL, SCR | INP | LIS, 0, false);            /* registered again: third party until vouched for */
    CHECK(sbx_core_load(buf, n) >= 0 && sbx_core_check(first, U, SBX_INPUT) == SBX_DENY);
    sbx_core_trust(first, true);
    CHECK(sbx_core_check(first, U, SBX_INPUT) == SBX_ASK);                  /* and it has to be granted anew */

    /* losing the vendor's signature (a key change) takes the restricted grants away */
    sbx_core_set(first, U, SBX_INPUT, true);
    sbx_core_trust(first, false);
    CHECK(sbx_core_origin(first) == APP_ORIGIN_THIRD_PARTY && sbx_core_check(first, U, SBX_INPUT) == SBX_DENY);
    sbx_core_trust(first, true);
    CHECK(sbx_core_check(first, U, SBX_INPUT) == SBX_ASK);
}

/* what a sandboxed app may launch: one program name, no arguments */
static void test_launch(void)
{
    char name[32];
    CHECK(sbx_launch_name("editor", name, sizeof(name)) && !strcmp(name, "editor"));
    CHECK(sbx_launch_name("  my-app2  ", name, sizeof(name)) && !strcmp(name, "my-app2"));
    const char *bad[] = { "", " ", "editor /etc/passwd", "editor x", "editor  x", "/system/apps/editor", "./editor",
                          "editor\t", "editor\n", "editor\nrm", "\teditor", "editor;rm", "editor|cat", "editor&",
                          "editor>x", "$(editor)", "`editor`", "edi\\tor", "Editor", "-editor", "edi.tor",
                          "caf\xc3\xa9", "a b", "editor \"\"", "editor ''", "editor -", "editor\r",
                          "01234567890123456789012345678901" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(!sbx_launch_name(bad[i], name, sizeof(name)));
    CHECK(!sbx_launch_name(NULL, name, sizeof(name)) && !sbx_launch_name("editor", NULL, 32));
    CHECK(!sbx_launch_name("editor", name, 6) && sbx_launch_name("editor", name, 7));       /* never truncated */
}

/* which settings a sandboxed app may read and change */
static void test_settings(void)
{
    const char *open[] = { "ui.dark", "ui.accent", "ui.transparency", "menubar.clock24", "time.zone", "input.method", "sound.output.volume" };
    const char *closed[] = { "session.autostart", "session.last_user", "privacy.remote_dev", "keyapp.autolock_min", "notify.mute.x",
                             "notify.dnd", "uix.dark", "ui", "ui.", "UI.dark", " ui.dark", "xui.dark", "sound", "timezone", "",
                             "ui.0123456789012345678901234567890" };
    for (unsigned i = 0; i < sizeof(open) / sizeof(open[0]); i++) CHECK(sbx_setting_key_ok(open[i]));
    for (unsigned i = 0; i < sizeof(closed) / sizeof(closed[0]); i++) CHECK(!sbx_setting_key_ok(closed[i]));
    CHECK(!sbx_setting_key_ok(NULL));
}

/* the manifest of a program file: "cannot tell" is never "declares nothing" */
struct mem { const uint8_t *p; size_t len; };
static int mem_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    const struct mem *m = ctx;
    if (off > m->len || n > m->len - off) return -1;
    memcpy(buf, m->p + off, n);
    return 0;
}

/* A minimal ELF64: header, `phnum` program headers (the last one PT_NOTE when note_len > 0), then the note */
static size_t make_elf(uint8_t *b, int phnum, const uint8_t *note, uint32_t note_len)
{
    size_t note_at = 64 + (size_t)phnum * 56;
    memset(b, 0, note_at + note_len);
    memcpy(b, "\177ELF\2\1\1", 7);
    b[32] = 64;                     /* e_phoff */
    b[54] = 56;                     /* e_phentsize */
    b[56] = (uint8_t)phnum;
    for (int i = 0; i < phnum; i++) b[64 + i * 56] = 1;                 /* PT_LOAD */
    if (note_len) {
        uint8_t *ph = b + 64 + (phnum - 1) * 56;
        ph[0] = 4;                                                      /* PT_NOTE */
        ph[8] = (uint8_t)note_at; ph[9] = (uint8_t)(note_at >> 8);      /* p_offset */
        ph[32] = (uint8_t)note_len; ph[33] = (uint8_t)(note_len >> 8);  /* p_filesz */
        memcpy(b + note_at, note, note_len);
    }
    return note_at + note_len;
}

static void test_elf(void)
{
    static uint8_t elf[4096], scratch[SBX_NOTE_SEGMENT_MAX], note[64], big[1200];
    struct sbx_manifest m = mk(DOCS | CLIP, 0), out;
    size_t nl = put_note(note, "c3os", SBX_NOTE_TYPE, &m, sizeof(m));
    size_t len = make_elf(elf, 2, note, (uint32_t)nl);
    struct mem f = { elf, len };
#define ELF_MANIFEST(file) sbx_elf_manifest(mem_read, (file), scratch, sizeof(scratch), &out)
    CHECK(ELF_MANIFEST(&f) == 0 && out.request == (DOCS | CLIP));

    /* a well-formed program without a manifest declares nothing: allowed */
    size_t plain = make_elf(elf, 2, NULL, 0);
    f.len = plain;
    CHECK(ELF_MANIFEST(&f) == SBX_E_NONE);
    size_t other_len = put_note(note, "GNU", 3, "abcd", 4);
    f.len = make_elf(elf, 1, note, (uint32_t)other_len);
    CHECK(ELF_MANIFEST(&f) == SBX_E_NONE);                               /* only somebody else's note */

    /* cannot tell: every cut of a good file, an empty file, not a program, no reader */
    nl = put_note(note, "c3os", SBX_NOTE_TYPE, &m, sizeof(m));
    len = make_elf(elf, 2, note, (uint32_t)nl);
    for (size_t cut = 0; cut < len; cut++) {
        f.len = cut;
        int r = ELF_MANIFEST(&f);
        CHECK(r == SBX_E_FILE);
    }
    f.len = len;
    elf[0] = 'X';
    CHECK(ELF_MANIFEST(&f) == SBX_E_FILE);
    elf[0] = 0177;
    elf[54] = 32;                                                       /* a program header size we do not read */
    CHECK(ELF_MANIFEST(&f) == SBX_E_FILE);
    elf[54] = 56;
    elf[56] = 17;                                                       /* too many program headers */
    CHECK(ELF_MANIFEST(&f) == SBX_E_FILE);
    elf[56] = 2;
    CHECK(sbx_elf_manifest(NULL, &f, scratch, sizeof(scratch), &out) == SBX_E_FILE);
    CHECK(sbx_elf_manifest(mem_read, &f, NULL, 0, &out) == SBX_E_FILE);
    CHECK(ELF_MANIFEST(&f) == 0);                                        /* and the file itself is still good */

    /* a malformed manifest is an error of its own, not "nothing" */
    struct sbx_manifest bad = m;
    bad.version = 9;
    nl = put_note(note, "c3os", SBX_NOTE_TYPE, &bad, sizeof(bad));
    f.len = make_elf(elf, 2, note, (uint32_t)nl);
    CHECK(ELF_MANIFEST(&f) == SBX_E_VERSION);
    nl = put_note(note, "c3os", SBX_NOTE_TYPE, &m, 8);                  /* descriptor too short */
    f.len = make_elf(elf, 2, note, (uint32_t)nl);
    CHECK(ELF_MANIFEST(&f) == SBX_E_SIZE);
    memset(big, 0, sizeof(big));
    f.len = make_elf(elf, 1, big, sizeof(big));                         /* a note segment larger than the limit */
    CHECK(ELF_MANIFEST(&f) == SBX_E_SIZE);
#undef ELF_MANIFEST
}

/* the queue of first-use questions */
static void test_queue(void)
{
    uint32_t s1 = 0, s2 = 0, s3 = 0, s[SBX_PQ_MAX + 1];
    struct sbx_pq_item q;
    int ans = 9;
    uint32_t t = 4000000000u;                   /* near the wrap of the millisecond clock on purpose */
    sbx_pq_reset();
    CHECK(!sbx_pq_front(t, &q) && sbx_pq_count() == 0);

    /* one question: shown, answered, picked up by its asker */
    CHECK(sbx_pq_ask(3, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED && s1 != 0);
    CHECK(sbx_pq_front(t, &q) && q.serial == s1 && q.app == 3 && q.uid == 1000 && q.perm == SBX_CLIPBOARD && !q.delivered);
    sbx_pq_delivered(s1, true);
    CHECK(sbx_pq_front(t, &q) && q.delivered);
    CHECK(sbx_pq_poll(s1, t + 50, &ans) == SBX_PQ_WAITING);
    CHECK(!sbx_pq_answer(s1 + 77, 1) && sbx_pq_answer(s1, 1) && !sbx_pq_answer(s1, 0));    /* once, and only that one */
    CHECK(!sbx_pq_front(t + 60, &q));                                   /* an answered question is not shown again */
    CHECK(sbx_pq_poll(s1, t + 100, &ans) == SBX_PQ_ANSWERED && ans == 1 && sbx_pq_count() == 0);
    CHECK(sbx_pq_poll(s1, t + 150, &ans) == SBX_PQ_EXPIRED);

    /* one place per (user, app); another user of the same app has its own */
    t += 1000;
    CHECK(sbx_pq_ask(3, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED);
    CHECK(sbx_pq_ask(3, 1000, SBX_FILES_DOCUMENTS, t, &s2) == SBX_PQ_BUSY);
    CHECK(sbx_pq_ask(3, 1001, SBX_CLIPBOARD, t, &s2) == SBX_PQ_QUEUED);
    CHECK(sbx_pq_ask(4, 1000, SBX_CLIPBOARD, t, &s3) == SBX_PQ_QUEUED && sbx_pq_count() == 3);
    CHECK(!sbx_pq_answer(s2, 1));                                       /* not on the screen: cannot be answered */

    /* with others waiting the question on the screen gives way after 30 s and ends undecided */
    for (uint32_t ms = 1000; ms <= SBX_PQ_SHARED_MS; ms += 1000) {
        CHECK(sbx_pq_poll(s1, t + ms, &ans) == SBX_PQ_WAITING);
        CHECK(sbx_pq_poll(s2, t + ms, &ans) == SBX_PQ_WAITING && sbx_pq_poll(s3, t + ms, &ans) == SBX_PQ_WAITING);
    }
    t += SBX_PQ_SHARED_MS + 500;
    CHECK(sbx_pq_poll(s2, t, &ans) == SBX_PQ_WAITING && sbx_pq_poll(s3, t, &ans) == SBX_PQ_WAITING);
    CHECK(sbx_pq_poll(s1, t, &ans) == SBX_PQ_EXPIRED);                  /* never "answered" */
    CHECK(sbx_pq_front(t, &q) && q.serial == s2 && q.uid == 1001);       /* the next in line is shown */
    CHECK(sbx_pq_answer(s2, 0) && sbx_pq_poll(s2, t + 10, &ans) == SBX_PQ_ANSWERED && ans == 0);
    CHECK(sbx_pq_front(t + 20, &q) && q.serial == s3);
    CHECK(sbx_pq_answer(s3, -1) && sbx_pq_poll(s3, t + 30, &ans) == SBX_PQ_ANSWERED && ans == -1);    /* dismissed */

    /* alone, a question may stay for two minutes */
    t += 1000;
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED);
    for (uint32_t ms = 1000; ms <= SBX_PQ_ALONE_MS; ms += 1000) CHECK(sbx_pq_poll(s1, t + ms, &ans) == SBX_PQ_WAITING);
    t += SBX_PQ_ALONE_MS + 500;
    CHECK(sbx_pq_poll(s1, t, &ans) == SBX_PQ_EXPIRED);

    /* two unanswered questions in a row: the app is kept quiet for five minutes, or until a new process */
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED);         /* one strike so far */
    for (uint32_t ms = 1000; ms <= SBX_PQ_ALONE_MS; ms += 1000) sbx_pq_poll(s1, t + ms, &ans);
    t += SBX_PQ_ALONE_MS + 500;
    CHECK(sbx_pq_poll(s1, t, &ans) == SBX_PQ_EXPIRED);
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t + 1000, &s1) == SBX_PQ_BACKOFF);
    CHECK(sbx_pq_ask(5, 1001, SBX_CLIPBOARD, t + 1000, &s2) == SBX_PQ_QUEUED);  /* another user of it is not affected */
    sbx_pq_cancel(s2);
    CHECK(sbx_pq_ask(6, 1000, SBX_CLIPBOARD, t + 1000, &s2) == SBX_PQ_QUEUED);  /* nor another app */
    sbx_pq_cancel(s2);
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t + SBX_PQ_BACKOFF_MS - 1000, &s1) == SBX_PQ_BACKOFF);
    sbx_pq_new_process(5, 1000);
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t + 2000, &s1) == SBX_PQ_QUEUED);
    sbx_pq_cancel(s1);
    /* ... and after the five minutes without a new process */
    sbx_pq_reset();
    t += 10000;
    for (int k = 0; k < 2; k++) {
        CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED);
        for (uint32_t ms = 1000; ms <= SBX_PQ_ALONE_MS; ms += 1000) sbx_pq_poll(s1, t + ms, &ans);
        t += SBX_PQ_ALONE_MS + 500;
        CHECK(sbx_pq_poll(s1, t, &ans) == SBX_PQ_EXPIRED);
    }
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t + 1, &s1) == SBX_PQ_BACKOFF);
    CHECK(sbx_pq_ask(5, 1000, SBX_CLIPBOARD, t + SBX_PQ_BACKOFF_MS + 1, &s1) == SBX_PQ_QUEUED);
    /* an answer clears the strikes */
    CHECK(sbx_pq_answer(s1, 0) && sbx_pq_poll(s1, t + SBX_PQ_BACKOFF_MS + 2, &ans) == SBX_PQ_ANSWERED);

    /* a full queue refuses at once; nothing waits forever for an asker that ended */
    sbx_pq_reset();
    t += 1000000;
    for (int i = 0; i < SBX_PQ_MAX; i++) CHECK(sbx_pq_ask(10 + i, 1000, SBX_CLIPBOARD, t, &s[i]) == SBX_PQ_QUEUED);
    CHECK(sbx_pq_ask(30, 1000, SBX_CLIPBOARD, t, &s[SBX_PQ_MAX]) == SBX_PQ_FULL && sbx_pq_count() == SBX_PQ_MAX);
    for (int i = 1; i < SBX_PQ_MAX; i++) sbx_pq_poll(s[i], t + SBX_PQ_STALE_MS, &ans);   /* the first asker has gone silent */
    CHECK(sbx_pq_front(t + SBX_PQ_STALE_MS + 100, &q) && q.serial == s[1] && sbx_pq_count() == SBX_PQ_MAX - 1);
    CHECK(sbx_pq_poll(s[0], t + SBX_PQ_STALE_MS + 200, &ans) == SBX_PQ_EXPIRED);
    sbx_pq_cancel(s[3]);
    CHECK(sbx_pq_count() == SBX_PQ_MAX - 2 && sbx_pq_poll(s[3], t + SBX_PQ_STALE_MS + 300, &ans) == SBX_PQ_EXPIRED);
    /* question numbers: never zero, never the number of a question that is still waiting */
    sbx_pq_reset();
    uint32_t seen[SBX_PQ_MAX];
    for (int i = 0; i < SBX_PQ_MAX; i++) {
        CHECK(sbx_pq_ask(40 + i, 1000, SBX_CLIPBOARD, t, &seen[i]) == SBX_PQ_QUEUED && seen[i] != 0);
        for (int k = 0; k < i; k++) CHECK(seen[k] != seen[i]);
    }
    sbx_pq_cancel(seen[0]);
    CHECK(sbx_pq_ask(40, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED);
    for (int k = 1; k < SBX_PQ_MAX; k++) CHECK(seen[k] != s1);
    CHECK(!sbx_pq_answer(seen[0], 1));                                  /* a cancelled question cannot be answered */
    /* a removed app takes its questions with it */
    sbx_core_reset();
    sbx_pq_reset();
    int a = reg("notes", NULL, NULL, CLIP, 0, false);
    CHECK(sbx_pq_ask(a, 1000, SBX_CLIPBOARD, t, &s1) == SBX_PQ_QUEUED && sbx_core_forget("notes") == 0 && sbx_pq_count() == 0);
}

/* retired app data: names and paths */
static void test_retired(void)
{
    char d[64];
    CHECK(sbx_retired_name(".retired-notes-1", "notes") && sbx_retired_name(".retired-notes-27", "notes"));
    CHECK(sbx_retired_name(".retired-a-1", "a") && sbx_retired_name(".retired-a-1-3", "a-1"));
    CHECK(!sbx_retired_name(".retired-a-1-3", "a"));                    /* that is the data of "a-1" */
    CHECK(!sbx_retired_name(".retired-a-1", "a-1"));                    /* no number after the id */
    CHECK(!sbx_retired_name(".retired-notes-", "notes") && !sbx_retired_name(".retired-notes", "notes"));
    CHECK(!sbx_retired_name(".retired-notes-1x", "notes") && !sbx_retired_name(".retired-notes-x1", "notes"));
    CHECK(!sbx_retired_name(".retired-notes2-1", "notes") && !sbx_retired_name("retired-notes-1", "notes"));
    CHECK(!sbx_retired_name("notes", "notes") && !sbx_retired_name(NULL, "notes") && !sbx_retired_name(".retired--1", ""));
    CHECK(!sbx_retired_name(".retired-notes-1", NULL));
    CHECK(sbx_retired_dir("/home/ann", "notes", 1, d, sizeof(d)) == 35 && !strcmp(d, "/home/ann/.appdata/.retired-notes-1"));
    CHECK(sbx_retired_dir("/home/ann/", "notes", 120, d, sizeof(d)) == 37 && !strcmp(d, "/home/ann/.appdata/.retired-notes-120"));
    CHECK(sbx_retired_dir("/home/ann", "notes", 1, d, 35) == -1 && sbx_retired_dir("/home/ann", "notes", 1, d, 36) == 35);
    CHECK(sbx_retired_dir("/", "notes", 1, d, sizeof(d)) == -1 && sbx_retired_dir("/home/ann", "../x", 1, d, sizeof(d)) == -1);
    CHECK(sbx_retired_dir(NULL, "notes", 1, d, sizeof(d)) == -1 && sbx_retired_dir("/home/ann", "a.b", 1, d, sizeof(d)) == -1);
    /* no sandboxed app reaches retired data: not the new owner of the id, not with the whole disk */
    sbx_core_reset();
    int a = reg("notes", NULL, NULL, DOCS | ALLF, 0, false);
    sbx_core_set(a, U, SBX_FILES_ALL, true);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/.retired-notes-1/db", "/home/ann", false) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/.retired-notes-1", "/home/ann", true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(a, U, "/home/ann/.appdata/notes/db", "/home/ann", true) == SBX_PATH_OK);
}

/* Who may capture the screen or inject input (win_screenshot_allowed() and win_inject_allowed()) */
static void test_capture_rule(void)
{
    const struct sbx_caller system = { .system = true, .uid = U };
    const struct sbx_caller granted = { .origin = APP_ORIGIN_FIRST_PARTY, .standing = SBX_ALLOW, .uid = U };
    struct sbx_caller denied = granted, undecided = granted, third = granted;
    denied.standing = SBX_DENY;
    undecided.standing = SBX_ASK;
    third.origin = APP_ORIGIN_THIRD_PARTY;                 /* even with a grant on record */
    const struct sbx_screen_state on = { .remote_dev = true, .signed_in = true, .unlocked = true, .uid = U };
    struct sbx_screen_state off = on, nobody = on, locked = on, other = on;
    off.remote_dev = false;
    nobody.signed_in = nobody.unlocked = false;
    locked.unlocked = false;
    other.uid = U + 1;

    CHECK(sbx_rule_screenshot(&system, &on) && sbx_rule_inject(&system, &on));
    CHECK(sbx_rule_screenshot(&granted, &on) && sbx_rule_inject(&granted, &on));
    const struct sbx_caller *no[] = { &denied, &undecided, &third };
    for (unsigned i = 0; i < 3; i++) CHECK(!sbx_rule_screenshot(no[i], &on) && !sbx_rule_inject(no[i], &on));
    const struct sbx_screen_state *closed[] = { &off, &nobody, &other };    /* for the system too */
    for (unsigned i = 0; i < 3; i++) {
        CHECK(!sbx_rule_screenshot(&system, closed[i]) && !sbx_rule_screenshot(&granted, closed[i]));
        CHECK(!sbx_rule_inject(&system, closed[i]) && !sbx_rule_inject(&granted, closed[i]));
    }
    CHECK(sbx_rule_screenshot(&granted, &locked) && !sbx_rule_inject(&granted, &locked));
    CHECK(sbx_rule_screenshot(&system, &locked) && !sbx_rule_inject(&system, &locked));
    CHECK(!sbx_rule_screenshot(&third, &locked));
    /* capture by an app: the remote switch plays no part, a locked screen refuses everybody */
    CHECK(sbx_rule_capture(&system, &on) && sbx_rule_capture(&granted, &on) && sbx_rule_capture(&granted, &off));
    CHECK(!sbx_rule_capture(&denied, &on) && !sbx_rule_capture(&undecided, &on));
    CHECK(sbx_rule_capture(&third, &on));                  /* any app the user granted */
    const struct sbx_screen_state *shut[] = { &nobody, &other, &locked };
    for (unsigned i = 0; i < 3; i++) CHECK(!sbx_rule_capture(&system, shut[i]) && !sbx_rule_capture(&granted, shut[i]));
}

static void test_jit(void)
{
    const char *list = "app.elf\nlibexec/render\n";
    size_t n = strlen(list);
    CHECK(sbx_jit_declares(list, n));
    CHECK(!sbx_jit_declares(list, n - 1));                  /* the last line has no newline */
    CHECK(!sbx_jit_declares("", 0));
    CHECK(!sbx_jit_declares("bin/x\n", 6));
    CHECK(!sbx_jit_declares("libexec/../app.elf\n", 19));
    CHECK(!sbx_jit_declares("app.elf\nlibexec/\n", 17));   /* one bad line spoils the file */

    CHECK(sbx_jit_listed(list, n, "web", "/data/apps/web/libexec/render"));
    CHECK(sbx_jit_listed(list, n, "web", "/data/apps/web/app.elf"));
    CHECK(!sbx_jit_listed(list, n, "web", "/data/apps/web/libexec/net"));      /* a program the helper starts */
    CHECK(!sbx_jit_listed(list, n, "web", "/data/apps/other/libexec/render"));
    CHECK(!sbx_jit_listed(list, n, "web", "/root/libexec/render"));            /* the same program elsewhere */
    CHECK(!sbx_jit_listed(list, n, "web", "/data/apps/web2/app.elf"));
    CHECK(!sbx_jit_listed(list, n, "web", "/data/apps/web/sub/app.elf"));

    /* a manifest note alone gives nothing */
    sbx_core_reset();
    int a = reg("web", "Web", "web", SBX_BIT(SBX_JIT), 0, false);
    CHECK(sbx_core_check(a, U, SBX_JIT) == SBX_DENY);
    CHECK(sbx_core_set(a, U, SBX_JIT, true) == -1);
    /* declared by the package: a third party is undecided, the vendor's app allowed */
    CHECK(sbx_core_jit(a, true) == 0);
    CHECK(sbx_core_check(a, U, SBX_JIT) == SBX_ASK);
    CHECK(sbx_core_trust(a, true) == 0);
    struct sbx_app_info info;
    CHECK(sbx_core_check(a, U, SBX_JIT) == SBX_ALLOW);
    CHECK(!sbx_core_info(a, U, &info) && (info.granted & SBX_BIT(SBX_JIT)) && !(info.decided & SBX_BIT(SBX_JIT)));
    /* the user's Deny wins, survives a new manifest, and goes when the declaration goes */
    CHECK(sbx_core_set(a, U, SBX_JIT, false) == 0);
    CHECK(sbx_core_check(a, U, SBX_JIT) == SBX_DENY);
    struct sbx_manifest m = mk(DOCS, 0);
    CHECK(sbx_core_refresh(a, &m) == 0 && sbx_core_check(a, U, SBX_JIT) == SBX_DENY);
    CHECK(sbx_core_jit(a, false) == 0 && sbx_core_check(a, U, SBX_JIT) == SBX_DENY);
    CHECK(sbx_core_jit(a, true) == 0 && sbx_core_check(a, U, SBX_JIT) == SBX_ALLOW);
    /* a third party's answer survives the trust check of the next start */
    CHECK(sbx_core_trust(a, false) == 0);
    CHECK(sbx_core_set(a, U, SBX_JIT, true) == 0);
    CHECK(sbx_core_trust(a, false) == 0 && sbx_core_check(a, U, SBX_JIT) == SBX_ALLOW);
    /* a damaged store may have lost a refusal: no default allow afterwards */
    CHECK(sbx_core_unset(a, U, SBX_JIT) == 0 && sbx_core_trust(a, true) == 0);
    CHECK(sbx_core_load((const uint8_t *)"junk", 4) == -1);
    CHECK(sbx_core_check(a, U, SBX_JIT) == SBX_ASK);
    sbx_core_reset();
}

static void test_codecs(void)
{
    const char *dec = "/system/apps/video-decoder", *dir = "/data/codecs/ffmpeg63/lib";
    CHECK(sbx_codec_folder(dec) && !strcmp(sbx_codec_folder(dec), dir));
    CHECK(sbx_codec_path(dec, dir) && sbx_codec_path(dec, "/data/codecs/ffmpeg63/lib/libc.so.6"));
    CHECK(!sbx_codec_path(dec, "/data/codecs") && !sbx_codec_path(dec, "/data/codecs/ffmpeg63"));
    CHECK(!sbx_codec_path(dec, "/data/codecs/ffmpeg63/share/x") && !sbx_codec_path(dec, "/data/codecs/ffmpeg61/lib/x"));
    CHECK(!sbx_codec_path(dec, "/data/codecs/ffmpeg63/libx") && !sbx_codec_path(dec, NULL));
    CHECK(!sbx_codec_path(dec, "/data/apps/x/app.elf") && !sbx_codec_path(dec, "/etc/shadow"));
    /* the program is its path in the system image: a name or an app's id is not enough */
    const char *other[] = { "video-decoder", "/system/apps/video", "/system/apps/video-decoder2",
                            "/data/apps/video-decoder/app.elf", "/root/video-decoder", "" };
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); i++) CHECK(!sbx_codec_path(other[i], dir));
    CHECK(!sbx_codec_folder(NULL));
    /* the folder itself is closed to every app, with every file right */
    CHECK(sbx_core_closed("lara", "/data/codecs", "/root"));
    CHECK(!sbx_core_closed("lara", "/data/codecs2", "/root"));
    /* the codec libraries are read by every app and no more than them: the rest of the folder stays closed */
    CHECK(!sbx_core_closed("lara", dir, "/root") && !sbx_core_closed("other", "/data/codecs/ffmpeg63/lib/libc.so.6", "/root"));
    CHECK(sbx_core_closed("lara", "/data/codecs/ffmpeg63/version", "/root"));
    CHECK(sbx_core_closed("lara", "/data/codecs/ffmpeg63/libx", "/root"));
    CHECK(sbx_core_closed("lara", "/data/codecs/ffmpeg64/lib/a.so", "/root"));
}

/* The package a path lies in, which the sandbox asks about when it looks for a shared library */
/* Drag and drop: what is never handed to a sandboxed app, whoever offers it */
static void test_drop_closed(void)
{
    static const char *const shut[] = {
        "/etc/passwd", "/etc/timezone", "/etc", "/data/apps/lara/app.elf", "/data/apps/other/data", "/proc/meminfo",
        "/dev/null", "/home/u/.ssh/id", "/home/u/.trash/f", "/mnt/usb/.Trash-1000/f", "/home/u/.appdata/other/f",
        "/home/v/.appdata/lara2/f",
    };
    for (unsigned i = 0; i < sizeof(shut) / sizeof(shut[0]); i++) CHECK(sbx_core_drop_closed("lara", shut[i], "/home/u"));
    CHECK(!sbx_core_drop_closed("lara", "/home/u/Documents/a.txt", "/home/u"));
    CHECK(!sbx_core_drop_closed("lara", "/home/u/.appdata/lara/own", "/home/u"));
    CHECK(!sbx_core_drop_closed("lara", "/tmp/a.txt", "/home/u") && !sbx_core_drop_closed("lara", "/etcetera", "/home/u"));
}

static void test_package_of(void)
{
    char id[32];
    CHECK(sbx_package_of("/data/apps/webkit", id, sizeof(id)) && !strcmp(id, "webkit"));
    CHECK(sbx_package_of("/data/apps/webkit/lib/x.so", id, sizeof(id)) && !strcmp(id, "webkit"));
    CHECK(!sbx_package_of("/data/apps", id, sizeof(id)) && !sbx_package_of("/data/apps/", id, sizeof(id)));
    CHECK(!sbx_package_of("/data/appsx/webkit/a", id, sizeof(id)) && !sbx_package_of(NULL, id, sizeof(id)));
    CHECK(!sbx_package_of("/data/apps/.pair", id, sizeof(id)) && !sbx_package_of("/data/apps/webkit.old/a", id, sizeof(id)));
    CHECK(!sbx_package_of("/data/apps/abcdefghij-abcdefghij-1234567890/a", id, sizeof(id)));
}

/* ---- the developer's tools ---- */
static int root_owned(void *ctx, const char *path, unsigned *uid, unsigned *mode)
{
    (void)ctx;
    *uid = !strncmp(path, "/usr/local", 10) ? U : 0;       /* a tree somebody else owns */
    if (strstr(path, "/Developer/bob")) *uid = U + 1;
    *mode = !strcmp(path, "/opt/open") ? 0777 : 0755;
    return 0;
}

static bool dev_reads(const char *p)  { return sbx_core_dev_path(p, U, "/home/ann", false, root_owned, NULL) == SBX_PATH_OK; }
static bool dev_writes(const char *p) { return sbx_core_dev_path(p, U, "/home/ann", true, root_owned, NULL) == SBX_PATH_OK; }

static void test_developer_paths(void)
{
    const char *own[] = { "/home/ann/Developer", "/home/ann/Developer/p/main.c", "/home/ann/Developer/.cargo/registry/x",
                          "/home/ann/Developer/p/target/libmacro.so" };
    for (unsigned i = 0; i < sizeof(own) / sizeof(own[0]); i++) CHECK(dev_reads(own[i]) && dev_writes(own[i]));
    const char *ro[] = { "/usr/bin/cc", "/usr/include/stdio.h", "/opt/rust/bin/rustc", "/lib/ld.so", "/etc/ssl/certs/a.pem",
                         "/etc/resolv.conf", "/proc/self/stat", "/etc/gitconfig", "/home/ann/.gitconfig",
                         "/home/ann/.config/git/config", "/home/ann/.config/git/ignore", "/home/ann/.config/git/attributes" };
    for (unsigned i = 0; i < sizeof(ro) / sizeof(ro[0]); i++) CHECK(dev_reads(ro[i]) && !dev_writes(ro[i]));
    const char *no[] = { "/home/ann", "/home/ann/Documents/a", "/home/ann/.ssh/id", "/home/ann/.profile",
                         "/home/ann/.appdata/notes/x", "/home/ann/Developer2/a", "/home/bob/Developer/a", "/tmp/a",
                         "/etc/passwd", "/etc/shadow", "/etc/sandbox.db", "/system/apps/terminal", "/bin/ls", "/data/apps/x/app.elf",
                         "/usr/local/bin/theirs", "/opt/open/tool", "/home/ann/.trash/a", "/", "relative",
                         "/home/ann/.git-credentials", "/home/ann/.config/git/credentials", "/home/ann/.config/git", "/home/ann/.gitconfig2",
                         "/home/bob/.gitconfig", "/etc/ssl" };
    for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) CHECK(!dev_reads(no[i]) && !dev_writes(no[i]));
    CHECK(!dev_reads("/home/ann/Developer/bob-tool") && !dev_writes("/home/ann/Developer/bob-tool"));
    CHECK(dev_writes("/dev/null"));
    CHECK(sbx_core_dev_path("/usr/bin/cc", U, "", false, root_owned, NULL) == SBX_PATH_NEVER);
    CHECK(sbx_core_dev_ancestor("/", "/home/ann") && sbx_core_dev_ancestor("/home/ann", "/home/ann"));
    CHECK(!sbx_core_dev_ancestor("/home/ann/Documents", "/home/ann") && !sbx_core_dev_ancestor("/home/bob", "/home/ann"));
}

static void test_developer_protected(void)
{
    sbx_core_reset();
    int app = reg("editor", "Editor", "editor", ALLF, 0, false);
    CHECK(app >= 0 && sbx_core_set(app, U, SBX_FILES_ALL, true) == 0);
    const char *kept[] = { "/home/ann/Developer", "/home/ann/Developer/p/a", "/home/ann", "/home" };
    for (unsigned i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
        CHECK(sbx_core_path(app, U, kept[i], "/home/ann", true) == SBX_PATH_NEVER);
    CHECK(sbx_core_path(app, U, "/home/ann/Developer/p/a", "/home/ann", false) == SBX_PATH_OK);
    CHECK(sbx_core_path(app, U, "/home/ann/notes.txt", "/home/ann", true) == SBX_PATH_OK);
    CHECK(sbx_core_path(app, U, "/home/ann/Developer2/a", "/home/ann", true) == SBX_PATH_OK);
}

static void test_developer_identity(void)
{
    sbx_core_reset();
    int dev = reg(SBX_DEV_ID, "Developer tools", SBX_DEV_ID, NET | SBX_BIT(SBX_NET_LISTEN), 0, false);
    CHECK(dev >= 0);
    CHECK(sbx_core_check(dev, U, SBX_NETWORK) == SBX_ALLOW);
    CHECK(sbx_core_check(dev, U, SBX_NET_LISTEN) == SBX_ASK);
    CHECK(sbx_core_check(dev, U, SBX_FILES_DOCUMENTS) == SBX_DENY);
    CHECK(sbx_core_check(dev, U, SBX_CAMERA) == SBX_DENY && sbx_core_check(dev, U, SBX_CLIPBOARD) == SBX_DENY);
    CHECK(sbx_core_set(dev, U, SBX_NETWORK, false) == 0 && sbx_core_check(dev, U, SBX_NETWORK) == SBX_DENY);
}

static void test_developer_switch(void)
{
    static uint8_t buf[SBX_STORE_MAX];
    sbx_core_reset();
    CHECK(!sbx_core_developer(U));
    CHECK(sbx_core_set_developer(0, true) == -1 && !sbx_core_developer(0));
    CHECK(sbx_core_set_developer(U, true) == 0 && sbx_core_developer(U) && !sbx_core_developer(U + 1));
    size_t n = sbx_core_save(buf, sizeof(buf));
    sbx_core_reset();
    CHECK(!sbx_core_developer(U));
    CHECK(sbx_core_load(buf, n) == 1 && sbx_core_developer(U));
    CHECK(sbx_core_find(SBX_DEV_SWITCH_ID) < 0);                    /* no app */
    CHECK(sbx_core_clear_user(U) == 0 && !sbx_core_developer(U));
    for (int i = 0; i < SBX_DEV_USERS; i++) CHECK(sbx_core_set_developer(U + i, true) == 0);
    CHECK(sbx_core_set_developer(U + SBX_DEV_USERS, true) == -1);
    CHECK(sbx_core_set_developer(U, false) == 0 && sbx_core_set_developer(U + SBX_DEV_USERS, true) == 0);
}

int main(void)
{
    test_jit();
    test_retired();
    test_queue();
    test_elf();
    test_capture_rule();
    test_settings();
    test_launch();
    test_origin();
    test_users();
    test_manifest();
    test_notes();
    test_table();
    test_dirs();
    test_long_id();
    test_libraries();
    test_paths();
    test_ancestors();
    test_system_paths();
    test_gpu_files();
    test_codecs();
    test_net_files();
    test_names_of_files();
    test_drop_closed();
    test_package_of();
    test_developer_paths();
    test_developer_protected();
    test_developer_identity();
    test_developer_switch();
    test_answer_without_asking();
    test_store();
    test_names();
    test_contacts();
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
