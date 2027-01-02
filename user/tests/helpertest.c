/* TEST PROGRAM (user/tests): the helpers of installed apps (docs/packages/helpers.md), driven by tools/helpers-qemu-test.py.
 * The test packages this one program as app.elf and as the helpers of an app; in the system image it stands for a
 * system app.
 *
 *   helpertest <command> [argument...] <command> ...
 *
 * The commands run in order, and each prints "R <command> [argument] <result>": the system call's own result, so a
 * refusal is its negative errno. spawn and passfd take all the arguments that follow as the child's commands, and
 * copy what the child prints to their own output. */
#include "c3os.h"
#include "c3sys.h"
#include "sandbox.h"

#define AT_FDCWD    (-100)
#define O_RDONLY    0
#define O_WRONLY    1
#define O_CREAT     0100
#define O_TRUNC     01000
#define O_DIRECTORY ABI_O_DIRECTORY
#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* The manifest: what an installed copy may ask for */
__attribute__((used, section(".note.c3os"), aligned(4))) static const struct {
    uint32_t namesz, descsz, type;
    char name[8];
    struct sbx_manifest m;
} note = { 5, sizeof(struct sbx_manifest), SBX_NOTE_TYPE, "c3os",
           { SBX_MANIFEST_VERSION, sizeof(struct sbx_manifest), SBX_BIT(SBX_FILES_DOCUMENTS) | SBX_BIT(SBX_NETWORK), 0, 0 } };

static int num(const char *s)
{
    int n = 0, neg = *s == '-';
    for (s += neg; *s >= '0' && *s <= '9'; s++) n = n * 10 + *s - '0';
    return neg ? -n : n;
}

static long open_at(long dir, const char *path, int flags) { return SC4(SYS_openat, dir, path, flags, 0644); }

static void result(const char *cmd, const char *arg, long r) { printf("R %s %s %d\n", cmd, arg, (int)r); }

/* A descriptor is printed as 0: only whether the call was allowed matters */
static void opened(const char *cmd, const char *arg, long fd)
{
    result(cmd, arg, fd < 0 ? fd : 0);
    if (fd >= 0) SC1(SYS_close, fd);
}

/* C3_spawn of this program's `argv`; fd1 and fd3 are the child's descriptors 1 and 3 (-1: none) */
static long spawn(const char *program, char **argv, uint32_t flags, uint32_t mem_kb, int fd1, int fd3,
                  const char *cwd, const char *label)
{
    struct c3_spawn_fd fds[2];
    struct c3_spawn req = { .program = program, .argv = (const char *const *)argv, .fds = fds, .flags = flags,
                            .mem_max_kb = mem_kb, .cwd = cwd, .label = label };
    if (fd1 >= 0) fds[req.fd_count++] = (struct c3_spawn_fd){ fd1, 1 };
    if (fd3 >= 0) fds[req.fd_count++] = (struct c3_spawn_fd){ fd3, 3 };
    return SC2(C3_spawn, &req, sizeof(req));
}

/* A child that runs `rest` (NULL ended), its output copied to ours, then its wait status */
static void run_child(const char *program, char **rest, uint32_t flags, uint32_t mem_kb, int fd3)
{
    char *argv[64];
    int n = 0, p[2], status = -1;
    argv[n++] = (char *)program;
    while (*rest && n < 63) argv[n++] = *rest++;
    argv[n] = NULL;
    if (pipe2(p, 0)) { result("pipe", "-", -1); return; }
    long pid = spawn(program, argv, flags, mem_kb, p[1], fd3, NULL, NULL);
    SC1(SYS_close, p[1]);
    if (pid < 0) { result("spawn", program, pid); SC1(SYS_close, p[0]); return; }
    char buf[256];
    for (long got; (got = SC3(SYS_read, p[0], buf, sizeof(buf))) > 0;) SC3(SYS_write, 1, buf, got);
    SC1(SYS_close, p[0]);
    waitpid((int)pid, &status, 0);
    result("child", program, status);
}

/* A child that only waits, started until `want` of them run or one is refused */
static void sleepers(const char *program, int want)
{
    char *argv[] = { (char *)program, "sleep", "30000", NULL };
    long r = 0;
    int n = 0;
    while (n < want && (r = spawn(program, argv, 0, 0, -1, -1, NULL, NULL)) >= 0) n++;
    printf("R sleepers %d %d\n", n, r < 0 ? (int)r : 0);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *c = argv[i];
        const char *a = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(c, "open")) { opened(c, a, open_at(AT_FDCWD, a, O_RDONLY)); i++; }
        else if (!strcmp(c, "openw")) { opened(c, a, open_at(AT_FDCWD, a, O_WRONLY)); i++; }
        else if (!strcmp(c, "create")) { opened(c, a, open_at(AT_FDCWD, a, O_WRONLY | O_CREAT)); i++; }
        else if (!strcmp(c, "trunc")) { opened(c, a, open_at(AT_FDCWD, a, O_RDONLY | O_TRUNC)); i++; }
        else if (!strcmp(c, "stat")) {
            uint8_t st[sizeof(struct linux_stat)];
            result(c, a, SC4(SYS_newfstatat, AT_FDCWD, a, st, 0)); i++;
        } else if (!strcmp(c, "access")) { result(c, a, SC3(SYS_faccessat, AT_FDCWD, a, 4)); i++; }
        else if (!strcmp(c, "list")) {
            uint8_t ent[256];
            long fd = open_at(AT_FDCWD, a, O_RDONLY | O_DIRECTORY);
            result("opendir", a, fd < 0 ? fd : 0);
            if (fd >= 0) {
                long r = SC3(SYS_getdents64, fd, ent, sizeof(ent));
                result(c, a, r < 0 ? r : 0);
                /* a path relative to a folder descriptor is no way around the check */
                long in = open_at(fd, "data.txt", O_RDONLY);
                result("dirfd", a, in < 0 ? in : 0);
                long out = open_at(fd, "../../other/lib/data.txt", O_RDONLY);
                result("dirfdout", a, out < 0 ? out : 0);
                long w = open_at(fd, "data.txt", O_WRONLY);
                result("dirfdw", a, w < 0 ? w : 0);
                SC1(SYS_close, fd);
            }
            i++;
        } else if (!strcmp(c, "mkdir")) { result(c, a, SC3(SYS_mkdirat, AT_FDCWD, a, 0755)); i++; }
        else if (!strcmp(c, "unlink")) { result(c, a, SC3(SYS_unlinkat, AT_FDCWD, a, 0)); i++; }
        else if (!strcmp(c, "chdir")) { result(c, a, SC1(SYS_chdir, a)); i++; }
        else if (!strcmp(c, "socket")) opened(c, "-", SC3(198, 2, 1, 0));
        else if (!strcmp(c, "resolve")) {
            uint32_t ip;
            result(c, "-", SC2(0x1071, "localhost", &ip));
        } else if (!strcmp(c, "netinfo")) {
            uint8_t info[256];
            result(c, "-", SC2(0x1070, 0, info));
        }
        else if (!strcmp(c, "win")) {
            struct c3_surface s;
            long r = SC4(C3_win_create, "helpertest", 120, 80, &s);
            result(c, "-", r < 0 ? r : 0);
        } else if (!strcmp(c, "clip")) { long r = SC0(C3_clip_size); result(c, "-", r == -C3_EPERM ? r : 0); }
        else if (!strcmp(c, "setting")) {
            int v = 0;
            result(c, "-", SC3(C3_setting_get_int, "ui.dark", 0, &v));
        } else if (!strcmp(c, "status")) { result(c, a, SC1(C3_sbx_status, num(a))); i++; }
        else if (!strcmp(c, "request")) { result(c, a, SC1(C3_sbx_request, num(a))); i++; }
        else if (!strcmp(c, "whoami")) {
            const char *d = getenv("C3_APPDATA");
            printf("R appdata %s\n", d ? d : "-");
        } else if (!strcmp(c, "mmapx")) {
            long m = SC6(SYS_mmap, 0, 4096, 3, 0x22, -1, 0);       /* PROT_READ | PROT_WRITE, private, anonymous */
            result(c, "-", m < 0 && m > -4096 ? m : SC3(SYS_mprotect, m, 4096, 5));   /* PROT_READ | PROT_EXEC */
        } else if (!strcmp(c, "readfd")) {
            char buf[64];
            long got = SC3(SYS_read, num(a), buf, sizeof(buf) - 1);
            buf[got > 0 ? got : 0] = 0;
            if (got > 0 && buf[got - 1] == '\n') buf[got - 1] = 0;
            printf("R readfd %d %s\n", (int)got, buf);
            i++;
        } else if (!strcmp(c, "restrict")) result(c, "-", SC1(C3_sbx_restrict, C3_RESTRICT_PLAYER));
        else if (!strcmp(c, "alloc")) {
            long bytes = (long)num(a) << 20;
            long m = SC6(SYS_mmap, 0, bytes, 3, 0x22, -1, 0);
            if (m > 0 || m < -4096)
                for (long o = 0; o < bytes; o += 4096) ((volatile char *)m)[o] = 1;
            result(c, a, m > 0 || m < -4096 ? 0 : m);
            i++;
        } else if (!strcmp(c, "sleep")) { sleep_ms((uint32_t)num(a)); i++; }
        else if (!strcmp(c, "spawnraw") || !strcmp(c, "spawncwd") || !strcmp(c, "spawnlabel")) {
            bool cwd = !strcmp(c, "spawncwd"), label = !strcmp(c, "spawnlabel");
            const char *program = cwd || label ? "probe" : a;
            char *args[] = { (char *)program, NULL };
            int status = 0;
            long pid = spawn(program, args, 0, 0, -1, -1, cwd ? a : NULL, label ? a : NULL);
            result(c, a, pid < 0 ? pid : 0);
            if (pid >= 0) waitpid((int)pid, &status, 0);
            i++;
        } else if (!strcmp(c, "sleepers")) { sleepers("probe", num(a)); i++; }
        else if (!strcmp(c, "alive")) {                            /* 0: none of the children has ended */
            int status = 0, pid = waitpid(-1, &status, C3_WNOHANG);
            printf("R alive %d %d\n", pid, status);
        }
        else if (!strcmp(c, "spawn") && i + 3 < argc) {          /* spawn <flags> <memory in KB> <name> command... */
            run_child(argv[i + 3], argv + i + 4, (uint32_t)num(argv[i + 1]), (uint32_t)num(argv[i + 2]), -1);
            break;
        } else if (!strcmp(c, "passsock") && i + 2 < argc) {     /* passsock <flags> <name> command... */
            long fd = SC3(198, 2, 1, 0);                          /* a TCP socket */
            result(c, "-", fd < 0 ? fd : 0);
            if (fd >= 0) run_child(argv[i + 2], argv + i + 3, (uint32_t)num(argv[i + 1]), 0, (int)fd);
            break;
        } else if (!strcmp(c, "passfd") && i + 3 < argc) {       /* passfd <path> <flags> <name> command... */
            long fd = open_at(AT_FDCWD, argv[i + 1], O_RDONLY);
            result(c, argv[i + 1], fd < 0 ? fd : 0);
            if (fd >= 0) run_child(argv[i + 3], argv + i + 4, (uint32_t)num(argv[i + 2]), 0, (int)fd);
            break;
        } else { printf("R unknown %s -1\n", c); return 2; }
    }
    return 0;
}
