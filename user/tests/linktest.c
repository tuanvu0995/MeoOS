/* TEST PROGRAM (user/tests): built into the image only with `make TEST=1` or `TESTS=1`.
 *
 * How the system calls take symbolic links (docs/system/links-design.md, section 4). The test case
 * tests/cases/36_links_follow.py plants them on the disk, with the folders this program expects; `sandbox` also
 * makes some with symlinkat().
 *
 *   linktest table <dir>      every call over the links in <dir>, from a program of the system
 *   linktest sandbox <dir>    the same rules as an installed app; <dir> is its own data folder
 *   linktest swap <dir>       swaps names between a folder, a file and links until <dir>/stop exists
 *   linktest race <dir>       opens through the swapped names: the allowed file or an error, never another
 *   linktest held <dir>       as an installed app: keeps <dir>/mov open while it is moved where the app may not
 *                             look; the descriptor gives nothing from then on
 *   linktest whoami           the path this process was loaded from, and its app's data folder
 *   linktest run <path> ...   starts <path> with the arguments that follow and prints what became of it
 *   linktest map <path>       asks for executable memory with the file's content
 *   linktest bench <dir>      time of stat() and open() of a path of 3 and of 8 names in <dir>'s disk
 *
 * Every check prints "ok <name>" or "FAIL <name> (<result>)"; the last line is "linktest: <n> failed". */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

enum { AT_FDCWD = -100, NOFOLLOW_AT = 0x100, REMOVEDIR = 0x200 };
enum { O_WRONLY = 1, O_CREAT = 0100, O_EXCL = 0200, O_DIRECTORY = ABI_O_DIRECTORY, O_NOFOLLOW = ABI_O_NOFOLLOW };
enum { NR_mkdirat = 34, NR_unlinkat = 35, NR_renameat = 38, NR_faccessat = 48, NR_chdir = 49, NR_fchmodat = 53,
       NR_fchownat = 54, NR_fchown = 55, NR_getuid = 174, NR_getgid = 176, NR_openat = 56, NR_close = 57, NR_read = 63, NR_readlinkat = 78, NR_newfstatat = 79,
       NR_symlinkat = 36, NR_statx = 291, NR_nanosleep = 101, NR_openat2 = 437 };
#define S_KIND(mode) ((mode) & 0170000u)
#define ROUNDS 4000

static int failed;

static void check(const char *name, int good, long got)
{
    if (good) printf("ok %s\n", name);
    else { printf("FAIL %s (%ld)\n", name, got); failed++; }
}
#define IS(name, call, want) do { long r_ = (long)(call); check(name, r_ == (want), r_); } while (0)

static long open_at(const char *path, int flags) { return SC4(NR_openat, AT_FDCWD, path, flags, 0644); }

/* What the file at `path` holds, in text: its length or the error of the open */
static long content(const char *path, int flags, char *text, size_t max)
{
    long fd = open_at(path, flags);
    text[0] = 0;
    if (fd < 0) return fd;
    long n = SC3(NR_read, fd, text, max - 1);
    SC1(NR_close, fd);
    if (n >= 0) text[n] = 0;
    return n;
}

static void holds(const char *name, const char *path, const char *want)
{
    char text[32];
    long n = content(path, 0, text, sizeof(text));
    check(name, n >= 0 && !strncmp(text, want, strlen(want)), n);
}

/* The kind of what stat() finds (S_IF*), or its error */
static long kind(const char *path, int flags)
{
    struct linux_stat st;
    long r = SC4(NR_newfstatat, AT_FDCWD, path, &st, flags);
    return r ? r : (long)S_KIND(st.mode);
}

static void owner(const char *name, const char *path, int flags, uint32_t uid, uint32_t gid)
{
    struct linux_stat st;
    long r = SC4(NR_newfstatat, AT_FDCWD, path, &st, flags);
    check(name, !r && st.uid == uid && st.gid == gid, r ? r : (long)st.uid * 100000 + st.gid);
}

/* Run by an ordinary user on a file of theirs whose group is not theirs (root's, 0) */
static void owners(const char *file)
{
    long uid = SC0(NR_getuid), gid = SC0(NR_getgid), fd = open_at(file, O_WRONLY);
    check("an ordinary user", uid > 0 && gid > 0, uid);
    check("the file opens", fd >= 0, fd);
    IS("the group the file has", SC5(NR_fchownat, AT_FDCWD, file, -1, 0, 0), 0);
    IS("its own group", SC5(NR_fchownat, AT_FDCWD, file, uid, gid, 0), 0);
    owner("is set", file, 0, (uint32_t)uid, (uint32_t)gid);
    IS("not group 0", SC5(NR_fchownat, AT_FDCWD, file, -1, 0, 0), -C3_EACCES);
    IS("nor another user", SC5(NR_fchownat, AT_FDCWD, file, 0, -1, 0), -C3_EACCES);
    IS("-1 on both", SC5(NR_fchownat, AT_FDCWD, file, -1, -1, 0), 0);
    IS("open file: its own group", SC3(NR_fchown, fd, -1, gid), 0);
    IS("open file: not group 0", SC3(NR_fchown, fd, -1, 0), -C3_EACCES);
    IS("open file: nor another user", SC3(NR_fchown, fd, 0, -1), -C3_EACCES);
    IS("open file: -1 on both", SC3(NR_fchown, fd, -1, -1), 0);
    owner("and nothing else changed", file, 0, (uint32_t)uid, (uint32_t)gid);
    SC1(NR_close, fd);
}

static long kind_statx(const char *path, int flags)
{
    uint8_t x[256];
    long r = SC5(NR_statx, AT_FDCWD, path, flags, 0x7ff, x);
    return r ? r : (long)S_KIND(*(uint16_t *)(x + 28));
}

static long real(const char *path, char *out, size_t max, unsigned flags)
{
    return SC4(C3_realpath, path, out, max, flags);
}

static long readlink_of(const char *path, char *out, size_t max)
{
    long n = SC4(NR_readlinkat, AT_FDCWD, path, out, max - 1);
    out[n > 0 ? n : 0] = 0;
    return n;
}

static void link_is(const char *name, const char *path, const char *want)
{
    char text[128];
    long n = readlink_of(path, text, sizeof(text));
    check(name, n == (long)strlen(want) && !strcmp(text, want), n);
}

/* Start a program of the disk and return what it exits with, or why it was not started */
static long run(const char *program)
{
    const char *argv[] = { "linktest", "whoami", program, NULL };
    struct c3_spawn req = { .program = program, .argv = argv };
    int pid = c3_spawn(&req);
    if (pid < 0) return pid;
    int status = 0;
    long r = SC4(260 /* wait4 */, pid, &status, 0, 0);
    return r < 0 ? r : (status >> 8) & 0xff;
}

/* openat2() with the how of `size` bytes: the descriptor is closed, 0 or the error */
static long open2(int dirfd, const char *path, uint64_t flags, uint64_t mode, uint64_t resolve, uint64_t size,
                  uint64_t more)
{
    uint64_t how[4] = { flags, mode, resolve, more };
    long fd = SC4(NR_openat2, dirfd, path, how, size);
    if (fd < 0) return fd;
    SC1(NR_close, fd);
    return 0;
}

enum { NO_SYMLINKS = 4, BENEATH = 8 };

/* What the quick way of open and stat must hand on to the walk: a link among the folders of a path. The open of a
 * folder once took such a path for one that is not there. */
static void through_a_parent(void)
{
    struct linux_stat st;
    long fd = open_at("to-dir/sub", O_DIRECTORY);
    check("open a folder through a link", fd >= 0, fd);
    if (fd >= 0) SC1(NR_close, fd);
    IS("a folder that is missing behind a link", open_at("to-dir/nothing", O_DIRECTORY), -C3_ENOENT);
    IS("a file where a folder is wanted", open_at("to-dir/inner", O_DIRECTORY), -C3_ENOTDIR);
    IS("a file where a folder is on the way", open_at("file/x", O_DIRECTORY), -C3_ENOTDIR);
    IS("stat through a link", kind("to-dir/sub", 0), 0040000);
    IS("lstat through a link", kind("to-dir/inner", NOFOLLOW_AT), 0100000);
    IS("statx through a link", kind_statx("to-dir/inner", 0), 0100000);
    IS("faccessat through a link", SC3(NR_faccessat, AT_FDCWD, "to-dir/inner", 0), 0);
    fd = open_at("to-dir/through", O_WRONLY | O_CREAT | O_EXCL);
    check("create through a link", fd >= 0, fd);
    if (fd >= 0) { SC3(64 /* write */, fd, "new", 3); SC1(NR_close, fd); }
    holds("in the folder the link names", "dir/through", "new");
    IS("O_EXCL through a link", open_at("to-dir/through", O_WRONLY | O_CREAT | O_EXCL), -C3_EEXIST);
    fd = open_at("to-dir/through", O_WRONLY | 01000 /* O_TRUNC */);
    check("truncate through a link", fd >= 0, fd);
    if (fd >= 0) SC1(NR_close, fd);
    SC4(NR_newfstatat, AT_FDCWD, "dir/through", &st, 0);
    IS("and the file is empty", st.size, 0);
}

/* The same through the calls of the C library (user/include/c3os.h), which meokit uses */
static void library(const char *dir)
{
    char text[256], want[256];
    struct vstat st;
    IS("lib: stat does not follow", vfs_stat("to-file", &st) ? -1 : st.type, VT_LINK);
    IS("lib: stat_follow does", vfs_stat_follow("to-file", &st) ? -1 : st.type, VT_FILE);
    IS("lib: open without following", vfs_open_nofollow("to-file", VO_READ), -C3_ELOOP);
    IS("lib: a new file never goes through a link", vfs_open("to-file", VO_WRITE | VO_CREAT | VO_EXCL), -C3_EEXIST);
    check("lib: the text of a link", vfs_link_text("to-file", text, sizeof(text)) == 4 && !strcmp(text, "file"), 0);
    ksnprintf(want, sizeof(want), "%s/dir/inner", dir);
    check("lib: the real path", vfs_real_path("to-dir/inner", text, sizeof(text), 0) > 0 && !strcmp(text, want), 0);
    ksnprintf(want, sizeof(want), "%s/to-dir", dir);
    IS("lib: no folder through a link", vfs_folder_open(want), -C3_ELOOP);
    int fd = vfs_folder_open(dir);
    check("lib: hold a folder", fd >= 0, fd);
    IS("lib: a link in it is not a folder", vfs_folder_open_at(fd, "to-dir"), -C3_ENOTDIR);
    IS("lib: nor a file", vfs_open_at(fd, "to-file", VO_READ), -C3_ELOOP);
    IS("lib: one name only", vfs_open_at(fd, "dir/inner", VO_READ), -C3_EINVAL);
    IS("lib: what a name is itself", vfs_stat_at(fd, "to-dir", &st) ? -1 : st.type, VT_LINK);
    IS("lib: a folder below", vfs_mkdir_at(fd, "held"), 0);
    int sub = vfs_folder_open_at(fd, "held");
    int f = vfs_open_at(sub, "one", VO_WRITE | VO_CREAT);
    check("lib: a file in it", f >= 0, f);
    IS("lib: the mode of the open file", vfs_fchmod(f, 0600), 0);
    IS("lib: and its owner", vfs_fchown(f, 0, 0), 0);
    int again = vfs_folder_again(sub);
    check("lib: the folder once more", again >= 0, again);
    vfs_close(again);
    vfs_close(f);
    IS("lib: moved within held folders", vfs_rename_at(sub, "one", sub, "two"), 0);
    struct vdirent entries[4];
    int n = vfs_folder_read(sub, entries, 4), seen = 0;
    for (int i = 0; i < n; i++) seen += !strcmp(entries[i].name, "two");
    check("lib: and listed", seen == 1, n);
    IS("lib: removed", vfs_remove_at(sub, "two", 0), 0);
    vfs_close(sub);
    IS("lib: and the folder", vfs_remove_at(fd, "held", 1), 0);
    vfs_close(fd);
}

static void table2(void)
{
    IS("openat2 as openat", open2(AT_FDCWD, "file", 0, 0, 0, 24, 0), 0);
    IS("no links: a plain path", open2(AT_FDCWD, "dir/inner", 0, 0, NO_SYMLINKS, 24, 0), 0);
    IS("no links: a link at the end", open2(AT_FDCWD, "to-file", 0, 0, NO_SYMLINKS, 24, 0), -C3_ELOOP);
    IS("no links: a link on the way", open2(AT_FDCWD, "to-dir/inner", 0, 0, NO_SYMLINKS, 24, 0), -C3_ELOOP);
    IS("no links: link/..", open2(AT_FDCWD, "to-sub/../inner", 0, 0, NO_SYMLINKS, 24, 0), -C3_ELOOP);
    long dir = open_at("dir", O_DIRECTORY);
    IS("beneath: a name", open2((int)dir, "inner", 0, 0, BENEATH, 24, 0), 0);
    IS("beneath: ..", open2((int)dir, "sub/../inner", 0, 0, BENEATH, 24, 0), -C3_EXDEV);
    IS("beneath: from the root", open2((int)dir, "/etc/hostname", 0, 0, BENEATH, 24, 0), -C3_EXDEV);
    IS("beneath: a link", open2((int)dir, "back", 0, 0, BENEATH, 24, 0), -C3_EXDEV);
    IS("beneath, no links: a link", open2((int)dir, "back", 0, 0, BENEATH | NO_SYMLINKS, 24, 0), -C3_ELOOP);
    IS("a longer how of zeros", open2(AT_FDCWD, "file", 0, 0, 0, 32, 0), 0);
    IS("a longer how with something in it", open2(AT_FDCWD, "file", 0, 0, 0, 32, 1), -C3_E2BIG);
    IS("a shorter how", open2(AT_FDCWD, "file", 0, 0, 0, 16, 0), -C3_EINVAL);
    IS("a mode without O_CREAT", open2(AT_FDCWD, "file", 0, 0644, 0, 24, 0), -C3_EINVAL);
    IS("an unknown way to resolve", open2(AT_FDCWD, "file", 0, 0, 1, 24, 0), -C3_EINVAL);
    IS("an empty folder", SC3(NR_mkdirat, AT_FDCWD, "gone-dir", 0755), 0);
    long gone = open_at("gone-dir", O_DIRECTORY);
    IS("removed while held", SC3(NR_unlinkat, AT_FDCWD, "gone-dir", REMOVEDIR), 0);
    IS("no name in it any more", SC4(NR_openat, gone, "new", O_WRONLY | O_CREAT, 0644), -C3_ENOENT);
    IS("nor a folder", SC3(NR_mkdirat, gone, "new", 0755), -C3_ENOENT);
    SC1(NR_close, gone);
    SC1(NR_close, dir);
}

/* <dir>/mov holds "file"; somebody moves it away once <dir>/ready is there, and makes <dir>/go when done */
static void held(const char *dir)
{
    if (SC1(NR_chdir, dir)) { check("enter the folder", 0, -1); return; }
    long mov = open_at("mov", O_DIRECTORY);
    check("hold the folder", mov >= 0, mov);
    long fd = SC4(NR_openat, mov, "file", 0, 0);
    check("open a name in it", fd >= 0, fd);
    SC1(NR_close, fd);
    SC1(NR_close, open_at("ready", O_WRONLY | O_CREAT));
    struct { int64_t sec, nsec; } nap = { 0, 100000000 };
    for (int i = 0; i < 600 && SC3(NR_faccessat, AT_FDCWD, "go", 0); i++) SC2(NR_nanosleep, &nap, 0);
    struct linux_stat st;
    IS("moved away: no open", SC4(NR_openat, mov, "file", 0, 0), -C3_EACCES);
    IS("no stat", SC4(NR_newfstatat, mov, "file", &st, 0), -C3_EACCES);
    IS("no new file", SC4(NR_openat, mov, "new", O_WRONLY | O_CREAT, 0644), -C3_EACCES);
    IS("no missing name told", SC4(NR_openat, mov, "nothing", 0, 0), -C3_EACCES);
    IS("no openat2", open2((int)mov, "file", 0, 0, BENEATH | NO_SYMLINKS, 24, 0), -C3_EACCES);
}

static void table(const char *dir)
{
    char path[256], text[128];
    if (SC1(NR_chdir, dir)) { check("enter the folder", 0, -1); return; }

    holds("open follows a link", "to-file", "plain");
    holds("and a link earlier in the path", "to-dir/inner", "inner");
    holds("and a chain of links", "chain", "plain");
    IS("O_NOFOLLOW refuses the link", open_at("to-file", O_NOFOLLOW), -C3_ELOOP);
    holds("O_NOFOLLOW follows earlier links", "to-dir/inner", "inner");
    IS("O_DIRECTORY with O_NOFOLLOW: not a folder", open_at("to-dir", O_DIRECTORY | O_NOFOLLOW), -C3_ENOTDIR);
    IS("stat follows", kind("to-file", 0), 0100000);
    IS("lstat does not", kind("to-file", NOFOLLOW_AT), 0120000);
    IS("statx follows", kind_statx("to-dir", 0), 0040000);
    IS("statx without following", kind_statx("to-dir", NOFOLLOW_AT), 0120000);
    IS("a trailing slash follows", kind("to-dir/", NOFOLLOW_AT), 0040000);
    IS("a trailing slash on a file", kind("to-file/", 0), -C3_ENOTDIR);
    IS("faccessat on a link", SC3(NR_faccessat, AT_FDCWD, "to-file", 0), 0);
    IS("faccessat on a dangling link", SC3(NR_faccessat, AT_FDCWD, "dangling", 0), -C3_ENOENT);
    IS("lstat of a dangling link", kind("dangling", NOFOLLOW_AT), 0120000);
    IS("a loop", kind("loop", 0), -C3_ELOOP);
    IS("a loop earlier in the path", kind("loop/x", NOFOLLOW_AT), -C3_ELOOP);
    holds("..: the real parent of the link's target", "to-sub/../inner", "inner");
    link_is("readlink", "to-file", "file");
    link_is("readlink behind a link", "to-dir/back", "../file");
    IS("readlink of a file", readlink_of("file", text, sizeof(text)), -C3_EINVAL);
    check("readlink cuts to the buffer", SC4(NR_readlinkat, AT_FDCWD, "to-file", text, 2) == 2, 0);

    long n = real("to-dir/back", path, sizeof(path), 0);
    ksnprintf(text, sizeof(text), "%s/file", dir);
    check("realpath", n == (long)strlen(text) + 1 && !strcmp(path, text), n);
    IS("realpath: too small a buffer", real("file", path, 4, 0), -C3_ERANGE);
    IS("realpath of a missing name", real("nothing", path, sizeof(path), 0), -C3_ENOENT);
    IS("realpath of a dangling link", real("dangling", path, sizeof(path), 0), -C3_ENOENT);
    IS("realpath: unknown flags", real("file", path, sizeof(path), 8), -C3_EINVAL);

    IS("O_CREAT|O_EXCL does not follow", open_at("to-nowhere", O_WRONLY | O_CREAT | O_EXCL), -C3_EEXIST);
    long fd = open_at("to-nowhere", O_WRONLY | O_CREAT);
    check("O_CREAT through a dangling link", fd >= 0, fd);
    if (fd >= 0) SC1(NR_close, fd);
    IS("makes its target", kind("made", NOFOLLOW_AT), 0100000);
    IS("mkdir on a link", SC3(NR_mkdirat, AT_FDCWD, "dangling", 0755), -C3_EEXIST);
    IS("mkdir with a slash", SC3(NR_mkdirat, AT_FDCWD, "new/", 0755), 0);
    IS("rename of a link with a slash", SC4(NR_renameat, AT_FDCWD, "to-empty/", AT_FDCWD, "gone"), -C3_ENOTDIR);
    IS("rmdir through a link with a slash", SC3(NR_unlinkat, AT_FDCWD, "to-empty/", REMOVEDIR), -C3_ENOTDIR);
    IS("chmod follows", SC3(NR_fchmodat, AT_FDCWD, "to-file", 0600), 0);
    struct linux_stat st;
    SC4(NR_newfstatat, AT_FDCWD, "file", &st, 0);
    check("and changes the target", (st.mode & 0777) == 0600, st.mode);
    IS("chown of the link itself", SC5(NR_fchownat, AT_FDCWD, "to-file", 1000, 1000, NOFOLLOW_AT), 0);
    owner("changes the link", "to-file", NOFOLLOW_AT, 1000, 1000);
    owner("and not the target", "file", 0, 0, 0);
    IS("chown: -1 keeps the group", SC5(NR_fchownat, AT_FDCWD, "file", 1000, -1, 0), 0);
    owner("and sets the user", "file", 0, 1000, 0);
    IS("chown: -1 keeps the user", SC5(NR_fchownat, AT_FDCWD, "file", 0xffffffffu, 1000, 0), 0);
    owner("and sets the group", "file", 0, 1000, 1000);
    IS("chown: no user 65536", SC5(NR_fchownat, AT_FDCWD, "file", 65536, 0, 0), -C3_EINVAL);
    IS("chown: no group 65535", SC5(NR_fchownat, AT_FDCWD, "file", 0, 65535, 0), -C3_EINVAL);
    owner("nothing is cut to fit", "file", 0, 1000, 1000);
    long held = open_at("file", O_WRONLY);
    IS("fchown: -1 keeps the group", SC3(NR_fchown, held, 5, -1), 0);
    owner("of the open file", "file", 0, 5, 1000);
    IS("fchown: -1 keeps the user", SC3(NR_fchown, held, -1, 0), 0);
    IS("fchown: no user 65536", SC3(NR_fchown, held, 65536, 0), -C3_EINVAL);
    IS("fchown: no group -2", SC3(NR_fchown, held, 0, -2), -C3_EINVAL);
    owner("is as before", "file", 0, 5, 0);
    IS("fchown back", SC3(NR_fchown, held, 0, 0), 0);
    SC1(NR_close, held);
    IS("unlink of \".\"", SC3(NR_unlinkat, AT_FDCWD, "to-empty/.", REMOVEDIR), -C3_EINVAL);
    IS("rename of \"..\"", SC4(NR_renameat, AT_FDCWD, "to-sub/..", AT_FDCWD, "gone"), -C3_EINVAL);
    holds("removed nothing", "dir/inner", "inner");
    IS("rename moves the link", SC4(NR_renameat, AT_FDCWD, "to-move", AT_FDCWD, "moved"), 0);
    IS("which is still a link", kind("moved", NOFOLLOW_AT), 0120000);
    IS("unlink removes the link", SC3(NR_unlinkat, AT_FDCWD, "moved", 0), 0);
    holds("and not its target", "file", "plain");

    library(dir);
    through_a_parent();
    table2();
    IS("start a program through a link", run("./to-prog"), 0);
    IS("a program behind a dangling link", run("./dangling"), -C3_ENOENT);
    IS("chdir follows", SC1(NR_chdir, "to-dir"), 0);
    n = SC2(17 /* getcwd */, path, sizeof(path));
    ksnprintf(text, sizeof(text), "%s/dir", dir);
    check("and the working directory is the real one", !strcmp(path, text), n);
}

/* <dir> is the data folder of the app; /root/.closed is outside it, and no grant reaches it */
static void sandbox(const char *dir)
{
    char path[256];
    if (SC1(NR_chdir, dir)) { check("enter the folder", 0, -1); return; }
    holds("a link inside the own folder", "inside", "allowed");
    holds("a link outside that leads into it", "/root/outer-link", "allowed");
    IS("a link to outside is refused", open_at("outside", 0), -C3_EACCES);
    IS("stat through it", kind("outside", 0), -C3_EACCES);
    IS("lstat of it is the app's own", kind("outside", NOFOLLOW_AT), 0120000);
    link_is("and so is readlink", "outside", "/root/.closed/file");
    IS("a link in a parent", open_at("out-dir/file", 0), -C3_EACCES);
    IS("a missing name behind it is not told", kind("out-dir/nothing", 0), -C3_EACCES);
    /* links are made where the app may write; what they lead to is checked when they are followed */
    SC3(NR_unlinkat, AT_FDCWD, "made", 0);
    IS("make a link in the own folder", SC3(NR_symlinkat, "inside", AT_FDCWD, "made"), 0);
    holds("and follow it", "made", "allowed");
    IS("a name that is taken", SC3(NR_symlinkat, "inside", AT_FDCWD, "made"), -C3_EEXIST);
    IS("an empty target", SC3(NR_symlinkat, "", AT_FDCWD, "empty"), -C3_ENOENT);
    IS("a link made to outside", SC3(NR_symlinkat, "/root/.closed/file", AT_FDCWD, "made-out"), 0);
    IS("leads nowhere it may not go", open_at("made-out", 0), -C3_EACCES);
    IS("no link in a folder outside", SC3(NR_symlinkat, "x", AT_FDCWD, "/root/.closed/made"), -C3_EACCES);
    SC3(NR_unlinkat, AT_FDCWD, "made", 0);
    SC3(NR_unlinkat, AT_FDCWD, "made-out", 0);
    IS("nor a missing target", kind("out-missing", 0), -C3_EACCES);
    IS("create through a dangling link", open_at("out-new", O_WRONLY | O_CREAT), -C3_EACCES);
    IS("create beside it", open_at("out-dir/made", O_WRONLY | O_CREAT), -C3_EACCES);
    IS("realpath to outside", real("outside", path, sizeof(path), 0), -C3_EACCES);
    IS("into a closed place", kind("to-shadow", 0), -C3_EACCES);
    IS("a link in a closed place is not followed", open_at("/root/.closed/back", 0), -C3_EACCES);
}

static void swap(const char *dir)
{
    if (SC1(NR_chdir, dir)) return;
    /* x is in turn the real folder and the link to the forbidden one, f the real file and a link to it */
    while (SC3(NR_faccessat, AT_FDCWD, "stop", 0)) {
        SC4(NR_renameat, AT_FDCWD, "x-dir", AT_FDCWD, "x");
        SC4(NR_renameat, AT_FDCWD, "f-file", AT_FDCWD, "f");
        SC4(NR_renameat, AT_FDCWD, "x", AT_FDCWD, "x-dir");
        SC4(NR_renameat, AT_FDCWD, "f", AT_FDCWD, "f-file");
        SC4(NR_renameat, AT_FDCWD, "x-link", AT_FDCWD, "x");
        SC4(NR_renameat, AT_FDCWD, "f-link", AT_FDCWD, "f");
        SC4(NR_renameat, AT_FDCWD, "x", AT_FDCWD, "x-link");
        SC4(NR_renameat, AT_FDCWD, "f", AT_FDCWD, "f-link");
    }
}

static void race(const char *dir)
{
    static const char *const paths[] = { "x/file", "f" };
    long opened = 0, refused = 0, wrong = 0;
    if (SC1(NR_chdir, dir)) { check("enter the folder", 0, -1); return; }
    for (int i = 0; i < ROUNDS; i++) {
        for (int k = 0; k < 2; k++) {
            char text[32];
            long n = content(paths[k], 0, text, sizeof(text));
            if (n < 0) refused++;
            else if (!strncmp(text, "allowed", 7)) opened++;
            else wrong++;
        }
    }
    printf("race: %ld opened, %ld refused, %ld wrong\n", opened, refused, wrong);
    check("never another file", !wrong, wrong);
    check("and both outcomes were seen", opened && refused, opened);
}

/* Nanoseconds of one stat(), or of one open() and close(), of a path without any link */
static long cost(const char *path, int open)
{
    enum { TIMES = 5000 };
    struct { int64_t sec, nsec; } from, to;
    struct linux_stat st;
    SC2(113 /* clock_gettime */, 1, &from);
    for (int i = 0; i < TIMES; i++) {
        if (!open) SC4(NR_newfstatat, AT_FDCWD, path, &st, 0);
        else SC1(NR_close, open_at(path, 0));
    }
    SC2(113, 1, &to);
    return ((to.sec - from.sec) * 1000000000 + to.nsec - from.nsec) / TIMES;
}

/* dir is a name in the root folder, so <dir>/f has 3 names in "/root/<dir>/f" */
static void bench(const char *dir)
{
    char three[128], eight[128], part[128];
    snprintf(three, sizeof(three), "%s/f", dir);
    snprintf(eight, sizeof(eight), "%s/c/d/e/g/h/f", dir);
    static const char *const made[] = { "", "/c", "/c/d", "/c/d/e", "/c/d/e/g", "/c/d/e/g/h" };
    for (unsigned i = 0; i < sizeof(made) / sizeof(made[0]); i++) {
        snprintf(part, sizeof(part), "%s%s", dir, made[i]);
        SC3(NR_mkdirat, AT_FDCWD, part, 0755);
    }
    SC1(NR_close, open_at(three, O_WRONLY | O_CREAT));
    SC1(NR_close, open_at(eight, O_WRONLY | O_CREAT));
    for (int i = 0; i < 2; i++) {
        const char *path = i ? eight : three;
        printf("bench: %d names: stat %ld ns, open %ld ns, errors %ld\n", i ? 8 : 3, cost(path, 0), cost(path, 1),
               (long)(kind(path, 0) != 0100000));
    }
}

/* Start `argv[0]` with this process's terminal: "run: started, exit <n>" or "run: refused <errno>" */
static int start(char **argv)
{
    static const struct c3_spawn_fd fds[] = { { 0, 0 }, { 1, 1 }, { 2, 2 } };
    struct c3_spawn req = { .program = argv[0], .argv = (const char *const *)argv, .fds = fds, .fd_count = 3 };
    int pid = c3_spawn(&req);
    if (pid < 0) { printf("run: refused %d\n", -pid); return 0; }
    int status = 0;
    SC4(260 /* wait4 */, pid, &status, 0, 0);
    printf("run: started, exit %d\n", (status >> 8) & 0xff);
    return 0;
}

static int map(const char *path)
{
    long fd = open_at(path, 0);
    if (fd < 0) { printf("map: not opened %ld\n", -fd); return 0; }
    long at = c3_syscall(222 /* mmap */, 0, 4096, 5 /* PROT_READ | PROT_EXEC */, 2 /* MAP_PRIVATE */, fd, 0);
    if (at < 0 && at > -4096) printf("map: refused %ld\n", -at);
    else printf("map: executable\n");
    return 0;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    if (!strcmp(what, "whoami")) {
        char exe[128];
        long n = readlink_of("/proc/self/exe", exe, sizeof(exe));
        const char *data = getenv("C3_APPDATA");
        printf("whoami: %s data: %s\n", exe, data ? data : "-");
        return n > 0 && (argc < 3 || !strstr(exe, "to-")) ? 0 : 1;
    }
    if (argc < 3) return 2;
    if (!strcmp(what, "run")) return start(argv + 2);
    if (!strcmp(what, "map")) return map(argv[2]);
    if (!strcmp(what, "table")) table(argv[2]);
    else if (!strcmp(what, "sandbox")) sandbox(argv[2]);
    else if (!strcmp(what, "bench")) { bench(argv[2]); return 0; }
    else if (!strcmp(what, "swap")) { swap(argv[2]); return 0; }
    else if (!strcmp(what, "race")) race(argv[2]);
    else if (!strcmp(what, "held")) held(argv[2]);
    else if (!strcmp(what, "owners")) owners(argv[2]);
    else return 2;
    printf("linktest: %d failed\n", failed);
    return failed != 0;
}
