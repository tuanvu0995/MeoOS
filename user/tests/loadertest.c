/* TEST PROGRAM (user/tests): a system program that names a dynamic linker outside the system (docs/security/security.md),
 * driven by tools/proc-test.py. It puts testloader.c where outloader names it and starts outloader in every way
 * that must be refused and in the one that must work. The kernel says on the console why a start failed; that
 * line is what tells ENOENT, EACCES and ENOEXEC apart. */
#include "c3os.h"
#include "c3sys.h"

#define FOLDER "/data/codecs/loader-test"
#define LOADER FOLDER "/ld"

enum { OP_ALLOW = 13, OP_PUT_LOADER = 14 };      /* proc/proc_test.c */
#define SC(nr, a, b, c) c3_syscall(nr, (long)(a), (long)(b), (long)(c), 0, 0, 0)
/* Not tried here: a link in the path. This system has no call that makes one. */

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

/* outloader with these rights taken away: its wait status; what its loader printed is printed here */
static int start(const char *what, unsigned flags)
{
    printf("case: %s\n", what);
    int p[2], status = -1;
    pipe2(p, 0);
    const char *argv[] = { "outloader", NULL };
    struct c3_spawn_fd fd = { p[1], 1 };
    struct c3_spawn req = { .program = "outloader", .argv = argv, .fds = &fd, .fd_count = 1, .flags = flags };
    int pid = c3_spawn(&req);
    vfs_close(p[1]);
    char text[512];
    int n = 0, r;
    while (n < (int)sizeof(text) - 1 && (r = vfs_read(p[0], text + n, sizeof(text) - 1 - (unsigned)n)) > 0) n += r;
    text[n] = 0;
    vfs_close(p[0]);
    if (n) printf("%s", text);
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    return status;
}

static void allow(int on) { SC(C3_test_object, OP_ALLOW, on, 0); }
static int put_loader(void) { return (int)SC(C3_test_object, OP_PUT_LOADER, LOADER, 0); }

#define REFUSED (127 << 8)      /* never became a program */

int main(void)
{
    vfs_mkdir("/data");
    vfs_mkdir("/data/codecs");
    vfs_mkdir(FOLDER);
    int put = put_loader();
    if (put) printf("put_loader: %d\n", put);
    CHECK("the loader is put in place", put == 0);

    allow(0);
    CHECK("the hook says no: refused", start("hook no", C3_SPAWN_MASK) == REFUSED);
    allow(1);
    CHECK("all four rights taken and the hook says yes: the loader runs, and is refused generated code",
          start("allowed", C3_SPAWN_MASK) == 0);
    CHECK("one right left: refused", start("mask incomplete", C3_SPAWN_MASK & ~C3_SPAWN_NO_SPAWN) == REFUSED);
    CHECK("no right taken: refused", start("no mask", 0) == REFUSED);

    vfs_chown(LOADER, 1000, 1000);
    CHECK("a loader that is not root's: refused", start("wrong owner", C3_SPAWN_MASK) == REFUSED);
    vfs_chown(LOADER, 0, 0);
    vfs_chmod(LOADER, 0775);
    CHECK("a loader others may write: refused", start("writable loader", C3_SPAWN_MASK) == REFUSED);
    vfs_chmod(LOADER, 0755);
    vfs_chmod("/data/codecs", 0777);
    CHECK("a folder above that others may write: refused", start("writable folder", C3_SPAWN_MASK) == REFUSED);
    vfs_chmod("/data/codecs", 0755);

    vfs_rename(LOADER, LOADER ".real");
    CHECK("no loader: refused", start("missing", C3_SPAWN_MASK) == REFUSED);
    vfs_rename(LOADER ".real", LOADER);
    CHECK("and it runs again when all is as before", start("again", C3_SPAWN_MASK) == 0);
    allow(0);
    vfs_remove(LOADER);
    vfs_remove(FOLDER);
    printf(bad ? "loadertest: %d failed\n" : "loadertest: all passed\n", bad);
    return bad;
}
