/* TEST PROGRAM (tools/venus/composer-test.py): stands where the composer of meo-vulkan stands, and in an app, and
 * says what each may do. Every line it prints is "probe[<who>] <what>: ok" or "...: <errno name>".
 *   composer [selftest]    as the package's libexec/composer: with no argument it tries everything and then waits
 *   composer child         the same tries, then ends
 *   app.elf                an ordinary app: tries, then runs the library's composer as its helper */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define C3_SPAWN        0x1009
#define HELPER          "/data/apps/meo-vulkan/libexec/composer"

struct spawn_fd { int32_t parent_fd, child_fd; };

struct spawn {
    const char *program;
    const char *const *argv, *const *envp;
    const void *fds;
    const char *cwd, *label;
    uint32_t fd_count, mem_max_kb, flags, over_win;
};

static const char *who;

static void said(const char *what, long r)
{
    const char *name = r >= 0 ? "ok" : errno == EPERM ? "EPERM" : errno == EACCES ? "EACCES" : errno == ENOENT ? "ENOENT"
                       : errno == EROFS ? "EROFS" : NULL;
    if (name) printf("probe[%s] %s: %s\n", who, what, name);
    else printf("probe[%s] %s: errno %d\n", who, what, errno);
    fflush(stdout);
}

static void opens(const char *what, const char *path, int flags)
{
    int fd = open(path, flags);
    said(what, fd);
    if (fd >= 0) close(fd);
}

static void tries(void)
{
    printf("probe[%s] uid: %d\n", who, (int)getuid());
    opens("passwd", "/etc/passwd", O_RDONLY);
    opens("preload", "/etc/ld.so.preload", O_RDONLY);
    opens("other-package", "/data/apps/vktest/app.elf", O_RDONLY);
    opens("own-package", HELPER, O_RDONLY);
    opens("own-package-write", HELPER, O_WRONLY);
    opens("new-file", "/data/probe-file", O_WRONLY | O_CREAT);
    opens("gpu", "/dev/gpu0", O_RDWR);
    opens("compose", "/dev/compose", O_RDWR);
    long pid = syscall(SYS_clone, CLONE_VM | CLONE_VFORK | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) _exit(0);
    said("vfork", pid);
    if (pid > 0) waitpid((pid_t)pid, NULL, 0);
    pid = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) _exit(0);
    said("fork", pid);
    if (pid > 0) waitpid((pid_t)pid, NULL, 0);
    char *const args[] = { (char *)"ls", NULL }, *const env[] = { NULL };
    const char *const sargs[] = { "ls", NULL };
    struct spawn q = { .program = "ls", .argv = sargs };
    long child = syscall(C3_SPAWN, &q, sizeof(q));
    said("spawn", child);
    if (child > 0) waitpid((pid_t)child, NULL, 0);
    if (!strcmp(who, "composer")) {                     /* last: it would not come back */
        said("exec", execve("/system/apps/ls", args, env));
    }
}

int main(int argc, char **argv)
{
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    int app = !strcmp(name, "app.elf") || !strcmp(name, "probeapp");
    if (argc > 1 && !strcmp(argv[1], "selftest")) return 0;
    who = app ? "app" : argc > 1 ? argv[1] : "composer";
    tries();
    if (app) {
        const char *const args[] = { HELPER, "child", NULL };
        int out[2];                                     /* a helper gets no terminal: it writes into a pipe */
        if (pipe(out)) return 1;
        const struct spawn_fd fds[] = { { out[1], 1 } };
        struct spawn q = { .program = HELPER, .argv = args, .fds = fds, .fd_count = 1 };
        long pid = syscall(C3_SPAWN, &q, sizeof(q));
        said("run-helper", pid);
        close(out[1]);
        char text[256];
        for (ssize_t n; pid > 0 && (n = read(out[0], text, sizeof(text))) > 0;) fwrite(text, 1, (size_t)n, stdout);
        if (pid > 0) waitpid((pid_t)pid, NULL, 0);
        return 0;
    }
    if (argc > 1) return 0;
    puts("probe[composer] done");
    fflush(stdout);
    for (;;) pause();
}
