/* Host test of the walk behind vfs_realpath() (fs/realpath.c) on a table of files. */
#include <stdlib.h>
#include "realpath.h"
#include "test.h"

struct file { const char *path; uint8_t type; const char *target; uint16_t uid, mode; };

#define D(p)        { p, VT_DIR, NULL, 0, 0755 }
#define F(p)        { p, VT_FILE, NULL, 0, 0644 }
#define L(p, to)    { p, VT_LINK, to, 0, 0777 }

static char long_target[VPATH_MAX + 8], half_target[VPATH_MAX - 8], long_name[VNAME_MAX + 1];

static struct file files[] = {
    D("/"), D("/home"), D("/home/ann"), D("/home/ann/docs"), F("/home/ann/docs/a"), F("/etc"), D("/tmp"),
    D("/secret"), F("/secret/key"), D("/home/ann/private"),
    L("/home/ann/abs", "/home/ann/docs"), L("/home/ann/rel", "docs"), L("/home/ann/up", "../ann/docs/a"),
    L("/home/ann/dangling", "/home/ann/docs/new"), L("/home/ann/lost", "/nowhere/new"),
    L("/home/ann/dev", "/dev/null"), L("/home/ann/proc", "/proc"), L("/home/ann/out", "/secret/key"),
    L("/home/ann/self", "self"), L("/home/ann/slash", "docs/"), L("/home/ann/tofile", "docs/a"),
    L("/home/ann/two", "rel/a"), L("/secret/inner", "/home/ann"), L("/home/ann/hop", "/secret/inner"),
    L("/home/ann/toroot", "/"), L("/home/ann/long", long_target), L("/home/ann/half", half_target),
    /* /tmp is sticky: a link of user 7 there, and one of user 0, the directory's owner */
    { "/tmp/seven", VT_LINK, "/home/ann", 7, 0777 }, L("/tmp/roots", "/home/ann"),
    { "/home/ann/locked", VT_DIR, NULL, 0, 0700 }, F("/home/ann/locked/f"),
};
static struct file chain[42];
static char chain_path[42][24], chain_to[42][24];

static const struct file *find(const char *path)
{
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        if (!strcmp(files[i].path, path)) return &files[i];
    for (size_t i = 0; i < sizeof(chain) / sizeof(chain[0]); i++)
        if (!strcmp(chain[i].path, path)) return &chain[i];
    return NULL;
}

static uint16_t caller;

static int t_stat(void *ctx, const char *abs, struct rp_node *out)
{
    (void)ctx;
    const struct file *f = find(abs);
    if (!f) return VE_NOENT;
    *out = (struct rp_node){ f->type, f->uid, 0, strcmp(abs, "/tmp") ? f->mode : 01777 };
    return 0;
}

static int t_readlink(void *ctx, const char *abs, char *buf, size_t cap)
{
    (void)ctx;
    const struct file *f = find(abs);
    if (!f || f->type != VT_LINK) return VE_INVAL;
    size_t n = strlen(f->target);
    if (n >= cap) return VE_NAMETOOLONG;
    memcpy(buf, f->target, n + 1);
    return (int)n;
}

static bool t_search(void *ctx, const struct rp_node *d) { (void)ctx; return !caller || d->uid == caller || (d->mode & 1); }

static bool t_virtual(void *ctx, const char *abs)
{
    (void)ctx;
    return (!strncmp(abs, "/proc", 5) && (!abs[5] || abs[5] == '/')) ||
           (!strncmp(abs, "/dev", 4) && (!abs[4] || abs[4] == '/'));
}

static bool t_closed(void *ctx, const char *link) { (void)ctx; return !strncmp(link, "/secret/", 8); }

static char out[VPATH_MAX];
static struct vfs_resolved res;

static int go(const char *cwd, const char *path, unsigned flags, const struct vfs_closed *closed)
{
    struct rp_ops ops = { t_stat, t_readlink, t_search, t_virtual, caller, NULL };
    struct rp_work *work = malloc(sizeof(*work));       /* from the heap, so that the sanitizer sees the ends */
    char *o = malloc(VPATH_MAX);
    int r = rp_resolve(&ops, cwd, path, flags, closed, work, o, &res);
    strcpy(out, o);
    free(o);
    free(work);
    return r;
}

#define OK(path, flags, want)      CHECK(go("/home/ann", path, flags, NULL) == 0 && !strcmp(out, want))
#define ERR(path, flags, err, at)  CHECK(go("/home/ann", path, flags, NULL) == (err) && !strcmp(out, at))
#define F_ VFS_FOLLOW_LAST

int main(void)
{
    memset(long_target, 'x', sizeof(long_target) - 1);
    long_target[0] = '/';
    for (size_t i = 0; i < sizeof(half_target) - 1; i++) half_target[i] = i % 8 ? 'y' : '/';
    memset(long_name, 'n', VNAME_MAX);
    for (int i = 0; i < 42; i++) {
        snprintf(chain_path[i], sizeof(chain_path[i]), "/home/c%d", i);
        snprintf(chain_to[i], sizeof(chain_to[i]), i ? "c%d" : "ann", i - 1);
        chain[i] = (struct file){ chain_path[i], VT_LINK, chain_to[i], 0, 0777 };
    }

    SECTION("plain paths are as vfs_resolve makes them");
    OK("docs/a", F_, "/home/ann/docs/a");
    OK("/home//ann/./docs/../docs/a", F_, "/home/ann/docs/a");
    OK("/", F_, "/");
    OK("../..", F_, "/");
    OK("../../..", F_, "/");

    SECTION("relative and absolute targets, links in the middle and at the end");
    OK("abs/a", F_, "/home/ann/docs/a");
    OK("rel/a", F_, "/home/ann/docs/a");
    OK("up", F_, "/home/ann/docs/a");
    OK("two", F_, "/home/ann/docs/a");
    OK("toroot/home", F_, "/home");
    OK("up", 0, "/home/ann/up");
    OK("rel", 0, "/home/ann/rel");
    OK("rel/a", 0, "/home/ann/docs/a");

    SECTION("\"..\" after a link is the real parent");
    OK("hop/..", F_, "/home");
    OK("abs/..", F_, "/home/ann");
    OK("abs/../docs/a", F_, "/home/ann/docs/a");

    SECTION("trailing slash");
    OK("rel/", 0, "/home/ann/docs");
    OK("slash", F_, "/home/ann/docs");
    ERR("docs/a/", F_, VE_NOTDIR, "/home/ann/docs/a");
    ERR("tofile/", 0, VE_NOTDIR, "/home/ann/docs/a");
    ERR("docs/a/.", F_, VE_NOTDIR, "/home/ann/docs/a");
    ERR("docs/a/x", F_, VE_NOTDIR, "/home/ann/docs/a/x");

    SECTION("40 links are followed, 41 are too many");
    CHECK(go("/", "/home/c39", F_, NULL) == 0 && !strcmp(out, "/home/ann"));
    CHECK(go("/", "/home/c40", F_, NULL) == VE_LOOP);
    CHECK(go("/", "/home/c40/docs", F_, NULL) == VE_LOOP);
    ERR("self", F_, VE_LOOP, "/home/ann/self");

    SECTION("what does not fit");
    ERR("long", F_, VE_NAMETOOLONG, "/home/ann/long");
    CHECK(go("/", "/home/ann/half/aaaaaaaaaaaa", F_, NULL) == VE_NAMETOOLONG);
    CHECK(go("/", long_name, F_, NULL) == VE_NAMETOOLONG);
    CHECK(go("/", long_target, F_, NULL) == VE_NAMETOOLONG);
    CHECK(go("/", "", F_, NULL) == VE_NOENT);

    SECTION("missing names and dangling links");
    ERR("dangling", F_, VE_NOENT, "/home/ann/docs/new");
    OK("dangling", F_ | VFS_MISSING_LAST_OK, "/home/ann/docs/new");
    ERR("lost", F_ | VFS_MISSING_LAST_OK, VE_NOENT, "/nowhere/new");
    CHECK(res.resolved == 0);                                /* nothing below the root was there */
    ERR("docs/new", F_, VE_NOENT, "/home/ann/docs/new");
    OK("docs/new", VFS_MISSING_LAST_OK, "/home/ann/docs/new");
    ERR("docs/new/", VFS_MISSING_LAST_OK, VE_NOENT, "/home/ann/docs/new");
    ERR("docs/no/such/../x", F_, VE_NOENT, "/home/ann/docs/no/x");
    CHECK(res.resolved == strlen("/home/ann/docs"));
    ERR("abs/no/.././y", F_, VE_NOENT, "/home/ann/docs/y");

    SECTION("into the virtual trees, and out again");
    OK("dev", F_, "/dev/null");
    OK("proc/self/status", F_, "/proc/self/status");
    OK("proc/../etc", F_, "/etc");
    OK("/dev/../home/ann/rel/a", F_, "/home/ann/docs/a");

    SECTION("a link in a closed place is refused for who has closed places");
    struct vfs_closed closed = { t_closed, NULL };
    CHECK(go("/", "/home/ann/hop", F_, &closed) == VE_ACCES && res.closed_link && !strcmp(out, "/secret/inner"));
    CHECK(go("/", "/secret/inner/docs/a", F_, &closed) == VE_ACCES && res.closed_link);
    CHECK(!strcmp(out, "/secret/inner/docs/a"));
    CHECK(go("/", "/secret/inner", 0, &closed) == 0 && !res.closed_link);         /* not followed: the link itself */
    CHECK(go("/", "/home/ann/out", F_, &closed) == 0 && !strcmp(out, "/secret/key") && !res.closed_link);
    CHECK(go("/", "/home/ann/hop", F_, NULL) == 0 && !strcmp(out, "/home/ann"));

    SECTION("sticky directory");
    caller = 7;
    OK("/tmp/seven/docs", F_, "/home/ann/docs");
    OK("/tmp/roots/docs", F_, "/home/ann/docs");
    caller = 8;
    ERR("/tmp/seven/docs", F_, VE_ACCES, "/tmp/seven/docs");
    OK("/tmp/seven", 0, "/tmp/seven");
    OK("/tmp/roots/docs", F_, "/home/ann/docs");
    caller = 0;
    ERR("/tmp/seven", F_, VE_ACCES, "/tmp/seven");       /* root too */

    SECTION("search permission on every directory walked");
    caller = 9;
    ERR("locked/f", F_, VE_ACCES, "/home/ann/locked/f");
    CHECK(res.resolved == strlen("/home/ann/locked"));
    ERR("locked/no", F_, VE_ACCES, "/home/ann/locked/no");       /* the refusal comes before ENOENT */
    ERR("locked/..", F_, VE_ACCES, "/home/ann");
    caller = 0;

    SECTION("the working directory is taken as it is");
    CHECK(go("/home/ann/rel", "a", F_, NULL) == VE_NOTDIR);
    CHECK(go("/home/ann/docs", "../rel/a", F_, NULL) == 0 && !strcmp(out, "/home/ann/docs/a"));
    CHECK(go("/home/ann/docs", "/home/ann/rel/a", F_, NULL) == 0);
    SECTION("no link may be followed");
    CHECK(go("/home/ann", "docs/a", F_ | VFS_NO_LINKS, NULL) == 0);
    CHECK(go("/home/ann", "rel/a", F_ | VFS_NO_LINKS, NULL) == VE_LOOP);
    CHECK(go("/home/ann", "rel/..", F_ | VFS_NO_LINKS, NULL) == VE_LOOP);    /* not textually */
    CHECK(go("/home/ann", "rel", VFS_NO_LINKS, NULL) == 0);                   /* the link itself is not followed */
    CHECK(go("/home/ann", "rel", F_ | VFS_NO_LINKS, NULL) == VE_LOOP);

    SECTION("the path as text, for one lookup");
    bool dir;
    CHECK(rp_plain("/home/ann", "docs//a", out, &dir) && !strcmp(out, "/home/ann/docs/a") && !dir);
    CHECK(rp_plain("/", "home/", out, &dir) && !strcmp(out, "/home") && dir);
    CHECK(rp_plain("/home", "/", out, &dir) && !strcmp(out, "/") && dir);
    CHECK(!rp_plain("/home/ann", "rel/../a", out, &dir));   /* ".." behind a link means something else */
    CHECK(!rp_plain("/home/ann", "./a", out, &dir));
    CHECK(!rp_plain("/", long_name, out, &dir) && !rp_plain("/", "", out, &dir));
    SECTION("a last name that is no entry");
    CHECK(vfs_dot_name(".") && vfs_dot_name("..") && vfs_dot_name("a/.") && vfs_dot_name("a/..//") && vfs_dot_name("/.."));
    CHECK(!vfs_dot_name("") && !vfs_dot_name("/") && !vfs_dot_name(".a") && !vfs_dot_name("..a") && !vfs_dot_name("...")
          && !vfs_dot_name("./a") && !vfs_dot_name("a./") && !vfs_dot_name("a.."));
    return test_end("test_realpath");
}
