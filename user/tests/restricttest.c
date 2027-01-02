/* restricttest: the player level of C3_sbx_restrict (docs/security/sandbox-design.md, "Restricted processes"), from inside
 * a process. Run by tools/restrict-qemu-test.py in an image built with TESTS=1 AUDIO=1, on a system with a display
 * and a sound device.
 *
 *   restricttest <file to play>    checks the refusals of the call itself, opens what a player would open,
 *                                  restricts itself, tries every system call number and what must still work,
 *                                  then waits for the user (the test) to resize its window
 *
 * One line per case goes to the system log: a restricted process has no terminal any more. */
#include "c3os.h"
#include "c3sys.h"
#include "win.h"
#include "sandbox.h"
#include "pty_syscall.h"
#include "uitheme.h"
#include "../../sdk/audio/dsp_core.h"
#include "clone_thread.h"

#define AT_FDCWD    (-100)
#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_CREAT     0100
#define O_DIRECTORY ABI_O_DIRECTORY
#define O_NONBLOCK  04000
#define EPERM_      (-C3_EPERM)
#define SC6(nr, a, b, c, d, e, f) c3_syscall(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

static int bad, count;

/* The system log takes 8 lines a second from a restricted process: wait, so that none is lost */
static void report(const char *what, bool ok)
{
    count++;
    if (!ok) bad++;
    kprintf("%s %s", ok ? "ok  " : "FAIL", what);
    sleep_ms(140);
}

static long open_at(const char *path, int flags) { return SC4(SYS_openat, AT_FDCWD, path, flags, 0644); }
static long shut(long fd) { return SC1(SYS_close, fd); }
static long restrict_me(void) { return SC1(C3_sbx_restrict, C3_RESTRICT_PLAYER); }

/* The call must refuse while `fd` is open */
static void busy_with(const char *what, long fd)
{
    bool ok = fd >= 0 && restrict_me() == -C3_EBUSY;
    if (fd >= 0) shut(fd);
    report(what, ok);
}

/* Every number restrict.c leaves a player. Anything else must answer EPERM, or ENOSYS where there is no call */
static bool left_to_a_player(long nr)
{
    static const uint16_t list[] = {
        SYS_brk, SYS_mmap, SYS_munmap, SYS_mprotect, SYS_madvise, SYS_exit, SYS_exit_group, C3_set_tls, C3_batch,
        SYS_read, SYS_readv, SYS_pread64, SYS_lseek, SYS_fstat, SYS_write, SYS_writev, SYS_close, SYS_fcntl,
        SYS_ioctl, SYS_getpid, SYS_gettid, SYS_getppid, SYS_getuid, SYS_geteuid, SYS_getgid, SYS_getegid,
        SYS_set_tid_address, SYS_sched_yield, SYS_futex, SYS_umask, SYS_rt_sigaction, SYS_rt_sigprocmask,
        /* sigaltstack, rt_sigsuspend, rt_sigpending, rt_sigtimedwait, rt_sigreturn: a process's own signals */
        132, 133, 136, 137, 139,
        SYS_prlimit64, SYS_getrlimit, SYS_uname, SYS_nanosleep, SYS_clock_nanosleep, SYS_clock_gettime,
        SYS_clock_getres, SYS_gettimeofday, SYS_getrandom, SYS_clone, SYS_set_robust_list, SYS_sched_getaffinity,
        C3_time_format, C3_log, C3_win_present, C3_win_wait,
        C3_win_surface, C3_win_surface_scaled, C3_win_close, C3_win_ctl, C3_win_set_fullscreen, C3_sbx_restrict, SYS_ppoll };
    for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) if (list[i] == nr) return true;
    return false;
}

static void sweep(void)
{
    int open_numbers = 0;
    for (long nr = 0; nr < C3_BASE + 0x100; nr++) {
        if (nr == 320) nr = C3_BASE;
        if (left_to_a_player(nr)) continue;
        long r = SC6(nr, 0, 0, 0, 0, 0, 0);
        if (r != EPERM_ && r != -C3_ENOSYS) { kprintf("FAIL number %d answered %d", (int)nr, (int)r); open_numbers++; }
    }
    report("every other system call number is refused", !open_numbers);
}

/* ---- threads: make system calls only, the C library is not thread-safe ---- */
#define THREADS       7                     /* besides the first: the 8 a restricted process may have */
#define STACK_BYTES   8192
#define FUTEX_WAIT_P  (0 | 128)
#define FUTEX_WAKE_P  (1 | 128)

static char stacks[THREADS + 1][STACK_BYTES] __attribute__((aligned(16)));
static volatile int tids[THREADS + 1], gate, running, escaped;
static const char *media;

static long start_thread(int i, void (*fn)(void *))
{
    return clone_call(THREAD_FLAGS, fn, NULL, stacks[i] + STACK_BYTES, &tids[i], &tids[i]);
}

/* The kernel clears the thread id and wakes its futex when the thread has exited */
static void join(int i)
{
    int tid;
    while ((tid = tids[i]) != 0) SC6(SYS_futex, &tids[i], FUTEX_WAIT_P, tid, 0, 0, 0);
}

static void open_gate(void)
{
    gate = 1;
    SC6(SYS_futex, &gate, FUTEX_WAKE_P, THREADS, 0, 0, 0);
}

static void waits(void *arg)
{
    while (!gate) SC6(SYS_futex, &gate, FUTEX_WAIT_P, 0, 0, 0, 0);
}

/* Under the level from its first instruction: the very first call of a thread must already be refused */
static void restricted_thread(void *arg)
{
    if (open_at(media, O_RDONLY) != EPERM_) __atomic_add_fetch(&escaped, 1, __ATOMIC_SEQ_CST);
    static struct { uint64_t next; int64_t offset; uint64_t pending; } head = { 0, 0, 0 };
    uint64_t cpus = 0;
    if (SC3(198, 1, 1, 0) != EPERM_ || SC2(C3_spawn, 0, 0) != EPERM_ || SC2(SYS_kill, 1, 9) != EPERM_ ||
        SC5(SYS_clone, 17, 0, 0, 0, 0) != -C3_EPERM || SC2(SYS_set_robust_list, &head, sizeof(head)) != 0 ||
        SC3(SYS_sched_getaffinity, 0, sizeof(cpus), &cpus) != (long)sizeof(cpus) || !cpus ||
        SC0(SYS_sched_yield) != 0 || restrict_me() != 0)
        __atomic_add_fetch(&escaped, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&running, 1, __ATOMIC_SEQ_CST);
    waits(arg);
}

static void threads(void)
{
    gate = 0;
    int made = 0;
    while (made < THREADS && start_thread(made, restricted_thread) > 0) made++;
    report("a restricted process makes threads", made == THREADS);
    report("a ninth thread is refused", start_thread(THREADS, waits) == -C3_EAGAIN);
    for (int i = 0; i < 400 && running != made; i++) sleep_ms(5);
    report("every thread is restricted from its start", running == THREADS && !escaped);
    open_gate();
    for (int i = 0; i < made; i++) join(i);
    sleep_ms(200);                          /* an ended thread counts until it has been cleaned up */
    gate = 1;
    report("a thread is made again after the others ended", start_thread(0, waits) > 0);
    join(0);
    report("clone for a new process or with a flag more is refused",
           SC5(SYS_clone, 17 /* fork() */, 0, 0, 0, 0) == -C3_EPERM &&
           SC5(SYS_clone, 17 | 0x100, 0, 0, 0, 0) == -C3_EINVAL &&
           SC5(SYS_clone, 0x4111 /* as posix_spawn's vfork */, 0, 0, 0, 0) == -C3_EPERM &&
           clone_call(THREAD_FLAGS | 0x4000 /* CLONE_VFORK */, waits, NULL, stacks[0] + STACK_BYTES, NULL, NULL) == -C3_EINVAL);
}

static void paint(int win, uint32_t color)
{
    struct gfx_surface s;
    if (win_surface(win, &s)) return;
    for (int y = 0; y < s.h; y++)
        for (int x = 0; x < s.w; x++) s.px[y * s.stride + x] = color;
    win_present(win);
}

int main(int argc, char **argv)
{
    static int16_t sound[2048];
    char text[64], back[16];
    int pipefd[2];
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "/tmp/second-launch")) {       /* the new instance the test script's launch must start */
        kprintf("restricttest: second instance started for the argument");
        return 0;
    }

    /* ---- the call itself ---- */
    report("another level is refused", SC1(C3_sbx_restrict, 1) == -C3_EINVAL && SC1(C3_sbx_restrict, 0) == -C3_EINVAL);
    busy_with("busy: a file open for writing", open_at("/tmp/restrict-w", O_WRONLY | O_CREAT));
    busy_with("busy: a file open for reading and writing", open_at("/tmp/restrict-w", O_RDWR));
    busy_with("busy: a folder", open_at("/tmp", O_DIRECTORY));
    busy_with("busy: a socket", SC3(198 /* socket */, 2, 2, 0));
    busy_with("busy: a pseudo-terminal", SC0(SYS_PTY_OPEN));
    busy_with("busy: the mixer", open_at("/dev/mixer", O_RDONLY));
    busy_with("busy: a recording stream", open_at("/dev/dsp", O_RDWR));
    long probe = open_at("/tmp/restrict-w", O_WRONLY);
    report("a refused call changes nothing", probe >= 0 && shut(probe) == 0 && SC1(C3_win_ctl, 0) != EPERM_);

    /* ---- open everything first ---- */
    int win = win_create("restricttest", 240, 160);
    if (win < 0) { kprintf("FAIL no window"); return 1; }
    win_set_resizable(win);
    win_set_title(win, "restricttest: playing");
    long dsp = open_at("/dev/dsp", O_WRONLY);
    long file = open_at(argv[1], O_RDONLY);
    report("window, playback stream, file and pipe are open", dsp >= 0 && file >= 0 && pipe2(pipefd, 0) == 0);
    paint(win, 0xff204060);

    /* dropping the second buffer after a resize takes that buffer's mapping only: the old front stays the
     * program's until it fetches the new surface */
    struct gfx_surface old_front, old_back, now;
    struct win_event resized;
    report("surface and second buffer", !win_surface(win, &old_front) && win_buffer_add(win, &old_back) > 0);
    report("resized", !win_resize(win, 250, 170) && !win_buffer_drop(win));
    *(volatile uint32_t *)old_front.px = 0xff204060;            /* a fault here ends the program */
    report("the old front can still be written after the drop", 1);
    report("and the new surface comes", !win_surface(win, &now) && now.w == 250);
    report("back to its size", !win_resize(win, 240, 160));
    paint(win, 0xff204060);
    while (win_wait(win, &resized, 100) == 1) { }               /* not the resize this test waits for later */

    media = argv[1];
    gate = 0;
    report("busy: a second thread", start_thread(0, waits) > 0 && restrict_me() == -C3_EBUSY);
    open_gate();
    join(0);
    long restricted;                        /* the ended thread counts until it has been cleaned up */
    for (int i = 0; (restricted = restrict_me()) == -C3_EBUSY && i < 100; i++) sleep_ms(10);
    report("restrict", restricted == 0);
    report("restrict again changes nothing", restrict_me() == 0);
    sweep();
    threads();

    /* ---- refusals by name, one per class ---- */
    struct win_opts o = { sizeof(o), 0, "second", WIN_POS_AUTO, WIN_POS_AUTO, 100, 80 };
    report("open a path", open_at(argv[1], O_RDONLY) == EPERM_ && open_at("/dev/dsp", O_WRONLY) == EPERM_);
    report("look at a path", SC4(SYS_newfstatat, AT_FDCWD, argv[1], back, 0) == EPERM_ && SC1(SYS_chdir, "/tmp") == EPERM_);
    report("new window", SC4(C3_win_create, "w", 100, 80, text) == EPERM_ && SC2(C3_win_create_ex, &o, text) == EPERM_);
    static const uint8_t ops[] = { 1, 3, 4, 6, 7, 8, 9, 10 };
    bool refused = true;
    for (unsigned i = 0; i < sizeof(ops); i++) refused &= SC4(C3_win_ctl, win, ops[i], 200, 200) == EPERM_;
    report("move, resize, raise, trust the window", refused);
    report("title and menus", SC2(C3_win_set_title, win, "x") == EPERM_ && SC2(C3_win_set_menus, win, "@x") == EPERM_);
    report("clipboard", SC2(C3_clip_set, "x", 1) == EPERM_ && SC2(C3_clip_get, back, 8) == EPERM_ && SC0(C3_clip_size) == EPERM_);
    report("notifications", SC4(C3_notify_post, "t", 1, "b", 1) == EPERM_);
    report("launch, spawn, new pipe", SC1(C3_launch, "counter") == EPERM_ && SC2(C3_spawn, text, 64) == EPERM_ && SC2(SYS_pipe2, pipefd, 0) == EPERM_);
    report("kill, itself included", SC2(SYS_kill, getpid(), 9) == EPERM_ && SC2(SYS_kill, 1, 9) == EPERM_);
    report("socket", SC3(198, 2, 1, 0) == EPERM_);
    report("no new window descriptor or event counter", SC0(C3_win_fd) == EPERM_ && SC2(SYS_eventfd2, 0, 0) == EPERM_);
    report("settings, read and write", SC3(C3_setting_get_int, "ui.dark", 0, back) == EPERM_ && SC2(C3_setting_set_int, "ui.dark", 1) == EPERM_);
    report("sandbox calls", SC1(C3_sbx_status, 0) == EPERM_ && SC1(C3_sbx_request, 0) == EPERM_);
    report("executable memory", SC6(SYS_mmap, 0, 4096, 7, 0x22, -1, 0) == EPERM_ && SC3(SYS_mprotect, sound, 4096, 5) == EPERM_);
    report("a file mapping", SC6(SYS_mmap, 0, 4096, 1, 0x02, file, 0) < 0);
    report("duplicate a descriptor", SC1(SYS_dup, file) == EPERM_);
    uint32_t v = 0;
    report("recording and mixer requests", SC3(SYS_ioctl, dsp, SNDCTL_DSP_GETISPACE, &v) == EPERM_ &&
           SC3(SYS_ioctl, dsp, SOUND_MIXER_WRITE_VOLUME, &v) == EPERM_ && SC3(SYS_ioctl, 1, 0x5413, &v) == EPERM_);
    report("another window", SC1(C3_win_present, win + 100) == -C3_ENOENT);
    /* the second buffer and the frame request: its own window only, and no other operation number */
    struct gfx_surface second;
    struct win_rect part = { 0, 0, 8, 8 };
    bool theirs = true;
    for (long op = 19; op <= 23; op++) theirs &= SC4(C3_win_ctl, win + 100, op, &part, &part) == -C3_ENOENT;
    report("no frame request or second buffer of another window", theirs);
    bool none = true;
    for (long op = 0; op < 64; op++)
        if (op != 2 && op != 5 && op != 11 && op != 17 && !(op >= 19 && op <= 23) && op != 25) none &= SC4(C3_win_ctl, win, op, 0, 0) == EPERM_;
    report("every other window operation is refused", none);
    int gen = win_buffer_add(win, &second);
    report("a second buffer of its own window", gen > 0 && win_back(win, &second) == gen);
    report("it is never executable", gen > 0 && SC3(SYS_mprotect, second.px, 4096, 5) == EPERM_);
    if (gen > 0) gfx_clear(&second, 0xff204060);
    report("swapped in", gen > 0 && win_flip(win, gen, 0, 0, 240, 160) > 0);
    int dropped = WIN_BUF_BUSY;
    for (int i = 0; i < 200 && dropped == WIN_BUF_BUSY; i++) {          /* until the answer is read */
        struct win_event frame;
        win_wait(win, &frame, 10);
        dropped = win_buffer_drop(win);
    }
    report("and given up again", dropped == 0 && win_back(win, &second) == WIN_BUF_GONE);
    /* the program cannot take a window buffer away, nor put memory of its own there (proc/syscall.c, mmap_range) */
    gen = win_buffer_add(win, &second);
    uint32_t *was = second.px;
    size_t bytes = (size_t)second.stride * second.h * 4;
    report("a window buffer cannot be unmapped", gen > 0 && SC2(SYS_munmap, was, bytes) < 0);
    report("... nor mapped over", SC6(SYS_mmap, was, bytes, 3, 0x32 /* private, anonymous, fixed */, -1, 0) < 0);
    report("... and it is handed out where it was", win_back(win, &second) == gen && second.px == was);
    for (int i = 0; i < 200 && win_buffer_drop(win) == WIN_BUF_BUSY; i++) sleep_ms(10);
    struct c3_call c = { .nr = SYS_openat, .arg = { (uint64_t)AT_FDCWD, (uint64_t)argv[1], 0 } };
    report("a refused call in a batch", c3_batch(&c, 1) == 1 && c.result == EPERM_);

    /* ---- what is left works ---- */
    long n = SC3(SYS_read, file, back, sizeof(back) - 1);
    back[n > 0 ? n : 0] = 0;
    report("the file reads", n > 0 && !strncmp(back, "PLAYME", 6));
    report("the file seeks", SC3(SYS_lseek, file, 0, 0) == 0 && SC4(SYS_pread64, file, back, 4, 2) == 4 && !strncmp(back, "AYME", 4));
    report("the file cannot be written", SC3(SYS_write, file, "x", 1) < 0);
    int32_t rate = 48000, channels = 2;
    report("playback requests", SC3(SYS_ioctl, dsp, SNDCTL_DSP_SPEED, &rate) == 0 && SC3(SYS_ioctl, dsp, SNDCTL_DSP_CHANNELS, &channels) == 0);
    report("the stream plays", SC3(SYS_write, dsp, sound, sizeof(sound)) == (long)sizeof(sound) && SC3(SYS_ioctl, dsp, SNDCTL_DSP_SYNC, 0) == 0);
    report("the pipe still writes and reads", SC3(SYS_write, pipefd[1], "hi", 2) == 2 && SC3(SYS_read, pipefd[0], back, 8) == 2);
    int on = 1;
    report("non-blocking pipe", SC3(SYS_ioctl, pipefd[0], 0x5421, &on) == 0 && SC3(SYS_read, pipefd[0], back, 8) == -C3_EAGAIN);
    struct { int32_t fd; int16_t events, revents; } set = { pipefd[0], 0x001 /* POLLIN */, 0 };
    int64_t wait[2] = { 0, 1000000 };
    report("wait for a descriptor", SC3(SYS_write, pipefd[1], "x", 1) == 1 && SC4(SYS_ppoll, &set, 1, wait, 0) == 1 &&
           SC3(SYS_read, pipefd[0], back, 8) == 1 && SC4(SYS_ppoll, &set, 1, wait, 0) == 0);
    report("close the pipe", shut(pipefd[1]) == 0 && SC3(SYS_read, pipefd[0], back, 8) == 0 && shut(pipefd[0]) == 0);
    report("the terminal is closed", SC3(SYS_read, 0, back, 8) == 0 && SC3(SYS_write, 1, "gone\n", 5) == 5);
    char *big = malloc(1 << 20);
    if (big) memset(big, 1, 1 << 20);
    report("memory", big != NULL);
    free(big);
    report("time and random numbers", SC3(SYS_getrandom, back, 8, 0) == 8 && millis() > 0);

    paint(win, 0xff208040);
    struct win_rect r;
    report("size and place of the window", win_get_rect(win, &r) == 0 && r.w == 240 && r.h == 160);
    /* the bottom right corner of the frame, for the test to drag */
    kprintf("restricttest: %d checks, %d failed; drag %d %d", count, bad, (int)(r.x + r.w), (int)(r.y + UI_TITLE_H + r.h));

    struct win_event ev;
    for (uint32_t end = millis() + 30000; millis() < end; ) {
        if (win_wait(win, &ev, 200) != 1) continue;
        if (ev.type == WIN_EV_OPEN) { kprintf("restricttest: FAIL handed a launch"); bad++; }
        if (ev.type != WIN_EV_RESIZE) continue;
        struct gfx_surface s;
        bool ok = win_surface(win, &s) == 0 && s.w == ev.x && s.h == ev.y && (s.w != 240 || s.h != 160);
        paint(win, 0xff804020);
        kprintf("restricttest: %s resized to %dx%d and drawn", ok ? "ok" : "FAIL", (int)ev.x, (int)ev.y);
        sleep_ms(1500);                     /* the test looks at the screen */
        win_close(win);
        return ok && !bad ? 0 : 1;
    }
    kprintf("restricttest: FAIL no resize arrived");
    return 1;
}
