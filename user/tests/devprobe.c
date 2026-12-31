/* TEST PROGRAM (user/tests): tells whether it has the developer mark and tries what the mark allows and refuses.
 * Driven by tools/devmark-test.py, which copies it to the places the mark is given from.
 *   devprobe                  "devprobe: mark <0|1>"
 *   devprobe spawn <prog> ... starts it (C3_spawn), waits, "devprobe: spawn <pid or -errno>"
 *   devprobe exec <prog> ...  execve; "devprobe: exec <-errno>" only if it was refused
 *   devprobe kill <pid>       signal 0, "devprobe: kill <result>"
 *   devprobe tasks            "devprobe: sees <n> tasks" (lines of /proc/tasks)
 *   devprobe read <path>      "devprobe: read <bytes or -errno>": also what "#!<devprobe> read" does with a script
 *   devprobe mkdir <path>     "devprobe: mkdir <result>"
 *   devprobe pass <path>      what a folder above ~/Developer allows, and any other refuses:
 *                             "devprobe: pass stat <r> chdir <r> open <r> readlink <r>", and after an open that worked
 *                             "devprobe: fd list <r> fchdir <r> size <bytes> chmod <r> below <r>"
 *   devprobe mkdirp <path>    as mkdir -p of GNU does it: from "/" down, one working directory after another,
 *                             "devprobe: mkdirp <result>" */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"
#include "abi.h"

enum { NR_mkdirat = 34, NR_chdir = 49, NR_fchdir = 50, NR_fchmod = 52, NR_openat = 56, NR_close = 57,
       NR_getdents64 = 61, NR_readlinkat = 78, NR_newfstatat = 79, NR_fstat = 80, NR_kill = 129, NR_execve = 221 };

static long open_folder(int dirfd, const char *path)
{
    return c3_syscall(NR_openat, dirfd, (long)path, ABI_O_DIRECTORY, 0, 0, 0);
}

static void pass(const char *path)
{
    static long long st[32];                    /* Linux's struct stat; the size is at byte 48 */
    static char entries[1024];
    long s = c3_syscall(NR_newfstatat, -100, (long)path, (long)st, 0, 0, 0);
    long c = c3_syscall(NR_chdir, (long)path, 0, 0, 0, 0, 0);
    long fd = open_folder(-100, path);
    long link = c3_syscall(NR_readlinkat, -100, (long)path, (long)entries, sizeof(entries), 0, 0);    /* realpath() */
    printf("devprobe: pass stat %ld chdir %ld open %ld readlink %ld\n", s, c, fd < 0 ? fd : 0, link);
    if (fd < 0) return;
    long list = c3_syscall(NR_getdents64, fd, (long)entries, sizeof(entries), 0, 0, 0);
    long f = c3_syscall(NR_fchdir, fd, 0, 0, 0, 0, 0);
    long got = c3_syscall(NR_fstat, fd, (long)st, 0, 0, 0, 0);
    long mode = c3_syscall(NR_fchmod, fd, 0777, 0, 0, 0, 0);
    long below = open_folder((int)fd, "ann");
    printf("devprobe: fd list %ld fchdir %ld size %ld chmod %ld below %ld\n", list, f, got ? got : (long)st[6], mode,
           below < 0 ? below : 0);
}

static long mkdirp(const char *path)
{
    char name[64];
    const char *at = "/";
    for (;;) {
        long fd = open_folder(-100, at), r = fd < 0 ? fd : c3_syscall(NR_fchdir, fd, 0, 0, 0, 0, 0);
        if (fd >= 0) c3_syscall(NR_close, fd, 0, 0, 0, 0, 0);
        if (r < 0) return r;
        while (*path == '/') path++;
        size_t n = 0;
        while (path[n] && path[n] != '/' && n < sizeof(name) - 1) n++;
        if (!n) return 0;
        memcpy(name, path, n);
        name[n] = 0;
        path += n;
        c3_syscall(NR_mkdirat, -100, (long)name, 0755, 0, 0, 0);     /* what counts is that one can go there */
        at = name;
    }
}

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "spawn") && argc > 2) {
        const char *av[8] = { 0 };
        for (int i = 2; i < argc && i < 9; i++) av[i - 2] = argv[i];
        struct c3_spawn req = { .program = argv[2], .argv = av };
        struct c3_spawn_fd fds[3] = { { 0, 0 }, { 1, 1 }, { 2, 2 } };
        req.fds = fds;
        req.fd_count = 3;
        int pid = c3_spawn(&req), status = 0;
        printf("devprobe: spawn %d\n", pid < 0 ? pid : 1);
        if (pid >= 0) waitpid(pid, &status, 0);
    } else if (!strcmp(c, "exec") && argc > 2) {
        const char *av[8] = { 0 };
        for (int i = 2; i < argc && i < 9; i++) av[i - 2] = argv[i];
        long r = SC3(NR_execve, argv[2], av, 0);
        printf("devprobe: exec %ld\n", r);
    } else if (!strcmp(c, "kill") && argc > 2) {
        int pid = 0;
        for (const char *d = argv[2]; *d >= '0' && *d <= '9'; d++) pid = pid * 10 + *d - '0';
        printf("devprobe: kill %ld\n", (long)SC2(NR_kill, pid, 0));
    } else if (!strcmp(c, "read") && argc > 2) {
        static char text[512];
        long fd = c3_syscall(56 /* openat */, -100, (long)argv[2], 0, 0, 0, 0);
        printf("devprobe: read %ld\n", fd < 0 ? fd : c3_syscall(63, fd, (long)text, sizeof(text), 0, 0, 0));
    } else if (!strcmp(c, "mkdir") && argc > 2) {
        printf("devprobe: mkdir %ld\n", c3_syscall(34 /* mkdirat */, -100, (long)argv[2], 0755, 0, 0, 0));
    } else if (!strcmp(c, "stat") && argc > 2) {
        static char st[256];
        printf("devprobe: stat %ld\n", c3_syscall(79 /* newfstatat */, -100, (long)argv[2], (long)st, 0, 0, 0));
    } else if (!strcmp(c, "closerange")) {
        /* 40..42 open, 41..42 closed by the range; then the flag, which closes nothing */
        long r[3], left[3];
        for (int i = 0; i < 3; i++) c3_syscall(24 /* dup3 */, 1, 40 + i, 0, 0, 0, 0);
        r[0] = c3_syscall(436, 41, ~0u, 0, 0, 0, 0);
        for (int i = 0; i < 3; i++) left[i] = c3_syscall(25 /* fcntl */, 40 + i, 1 /* F_GETFD */, 0, 0, 0, 0);
        r[1] = c3_syscall(436, 40, 40, 4 /* CLOEXEC */, 0, 0, 0);
        r[2] = c3_syscall(436, 5, 4, 0, 0, 0, 0);
        printf("devprobe: closerange %ld %ld %ld left %ld %ld %ld flag %ld\n", r[0], r[1], r[2], left[0], left[1], left[2],
               c3_syscall(25, 40, 1, 0, 0, 0, 0));
    } else if (!strcmp(c, "pass") && argc > 2) {
        pass(argv[2]);
    } else if (!strcmp(c, "mkdirp") && argc > 2) {
        printf("devprobe: mkdirp %ld\n", mkdirp(argv[2]));
    } else if (!strcmp(c, "tasks")) {
        static char text[16384];
        int fd = vfs_open("/proc/tasks", 1), got = 0, r = fd, lines = 0;
        while (fd >= 0 && (r = vfs_read(fd, text + got, (uint32_t)sizeof(text) - (uint32_t)got)) > 0) got += r;
        for (int i = 0; i < got; i++) lines += text[i] == '\n';
        printf("devprobe: sees %d tasks\n", fd < 0 ? fd : lines - 1);       /* without the header */
    } else {
        printf("devprobe: mark %ld\n", (long)SC2(C3_test_object, 15, 0));
    }
    return 0;
}
