/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * ptytest: self-test of the pty system calls (kernel/pty_sys.c, docs/system/pty-design.md). Run by tools/pty-test.py.
 *   ptytest                 window size, bad pointers, non-blocking write, blocking read, end of session, reuse,
 *                           the start folder of a shell
 *   ptytest block           open a pty, start a shell and sit in read() for ever (to be killed from outside)
 *   ptytest reuse           close sessions while they start and take their slots again at once
 *   ptytest churn <id> <n>  n rounds of open, resize, run a command, read, close; several copies run at once
 *   ptytest deny            what a caller without the "system" permission gets (needs a -DPTY_TEST kernel)
 *   ptytest size [file]     the size of the terminal this runs on, as its session sees it (written to file)
 *   ptytest clipset <n>     put n lines of a known text on the clipboard
 *   ptytest clipget         print the clipboard between two marker lines
 *   ptytest filecheck <file> <n>   is the file exactly the n lines of clipset? */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "pty_syscall.h"
#include "win.h"

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

#define KERNEL_ADDR KERNEL_ADDRESS
#define UNMAPPED    0x1000ul

static long pread(int fd, void *buf, unsigned long n, unsigned ms) { return SC4(SYS_PTY_READ, fd, buf, n, ms); }

/* Read with a timeout until `want` shows up in the output; what was read is left in out */
static bool expect(int fd, const char *want, char *out, int max, unsigned ms)
{
    int len = 0;
    uint32_t end = millis() + ms;
    out[0] = 0;
    while ((int32_t)(end - millis()) > 0 && len < max - 1) {
        long r = pread(fd, out + len, (unsigned long)(max - 1 - len), 100);
        if (r == 0) break;
        if (r > 0) { len += (int)r; out[len] = 0; if (strstr(out, want)) return true; }
    }
    return strstr(out, want) != NULL;
}

/* A shell that PTY_IOC_SPAWN (no folder) or PTY_IOC_SPAWN_IN started: does it stand in `want`? NULL want: put
 * the folder it stands in into home. */
static bool lands(unsigned long req, const void *dir, const char *want, char *home, int max)
{
    static char out[4096], line[1100];
    int fd = (int)SC0(SYS_PTY_OPEN);
    bool ok = fd >= 0 && SC3(SYS_ioctl, fd, req, dir) > 0 && expect(fd, "# ", out, sizeof(out), 5000);
    if (ok) {
        SC3(SYS_write, fd, "HIGHLIGHT=0\r", 12);
        expect(fd, "# ", out, sizeof(out), 5000);
        while (pread(fd, out, sizeof(out) - 1, 200) > 0) { }
        SC3(SYS_write, fd, "pwd\r", 4);
        ok = expect(fd, "# ", out, sizeof(out), 5000);
        char *s = strstr(out, "\r\n"), *e = s ? strstr(s + 2, "\r\n") : NULL;
        ok = ok && e != NULL;
        if (ok) {
            *e = 0;
            if (!want) strlcpy(home, s + 2, (size_t)max);
            else if (!(ok = !strcmp(s + 2, want))) printf("  in \"%s\", not \"%s\"\n", s + 2, want);
        }
    }
    if (fd >= 0) SC1(SYS_close, fd);
    return ok;
}

/* PTY_IOC_SPAWN_IN: the folder is used as it is, and one that cannot be used leaves the shell in home */
static void folders(void)
{
    static const char odd[] = "/tmp/pt dir \xc3\xa9 'q' $(reboot);&";
    static char home[256], longer[5000];
    CHECK("the home folder of a plain shell", lands(PTY_IOC_SPAWN, NULL, NULL, home, sizeof(home)));
    vfs_mkdir(odd);
    CHECK("a shell starts in the folder given, whatever its name holds", lands(PTY_IOC_SPAWN_IN, odd, odd, NULL, 0));
    CHECK("no folder: home", lands(PTY_IOC_SPAWN_IN, NULL, home, NULL, 0));
    CHECK("an empty name: home", lands(PTY_IOC_SPAWN_IN, "", home, NULL, 0));
    CHECK("a folder that does not exist: home", lands(PTY_IOC_SPAWN_IN, "/tmp/pt-none", home, NULL, 0));
    CHECK("a file instead of a folder: home", lands(PTY_IOC_SPAWN_IN, "/etc/passwd", home, NULL, 0));
    memset(longer, 'a', sizeof(longer) - 1);
    longer[0] = '/';
    CHECK("a name longer than a path may be: home", lands(PTY_IOC_SPAWN_IN, longer, home, NULL, 0));
    int fd = (int)SC0(SYS_PTY_OPEN);
    CHECK("PTY_IOC_SPAWN_IN with an unmapped folder", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN_IN, UNMAPPED) == -C3_EFAULT);
    CHECK("PTY_IOC_SPAWN_IN with a kernel address", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN_IN, KERNEL_ADDR) == -C3_EFAULT);
    CHECK("... and the pty takes a session afterwards", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN_IN, odd) > 0);
    CHECK("... only one", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN_IN, odd) == -C3_EAGAIN);
    SC1(SYS_close, fd);
}

static int test(void)
{
    char buf[512];
    struct winsize ws;
    long r;

    int fd = (int)SC0(SYS_PTY_OPEN);
    CHECK("open", fd >= 0);
    if (fd < 0) { printf("FAILED\n"); return 1; }

    /* 1. window size */
    memset(&ws, 0, sizeof(ws));
    CHECK("TIOCGWINSZ gives the default 80x24", SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 80 && ws.ws_row == 24);
    ws = (struct winsize){ 43, 132, 0, 0 };
    CHECK("TIOCSWINSZ", SC3(SYS_ioctl, fd, TIOCSWINSZ, &ws) == 0);
    memset(&ws, 0, sizeof(ws));
    CHECK("TIOCGWINSZ gives the size last set", SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 132 && ws.ws_row == 43);
    /* what the Terminal does on maximize and restore: every size set is the size read back */
    bool sizes = true;
    static const uint16_t grid[][2] = { { 99, 33 }, { 80, 24 }, { 237, 64 }, { 2, 2 }, { 1000, 1000 }, { 132, 43 } };
    for (unsigned i = 0; i < sizeof(grid) / sizeof(grid[0]); i++) {
        ws = (struct winsize){ grid[i][1], grid[i][0], 0, 0 };
        sizes &= SC3(SYS_ioctl, fd, TIOCSWINSZ, &ws) == 0;
        memset(&ws, 0, sizeof(ws));
        sizes &= SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == grid[i][0] && ws.ws_row == grid[i][1];
    }
    CHECK("TIOCGWINSZ follows a row of size changes (maximize, restore)", sizes);
    ws = (struct winsize){ 0, 0, 0, 0 };
    CHECK("TIOCSWINSZ refuses 0x0", SC3(SYS_ioctl, fd, TIOCSWINSZ, &ws) == -C3_EINVAL);
    CHECK("... and the size is unchanged", SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 132 && ws.ws_row == 43);
    CHECK("unknown ioctl", SC3(SYS_ioctl, fd, 0x1234, 0) == -C3_ENOTTY);

    /* a page whose neighbour is not mapped: an 8-byte struct at its last 4 bytes straddles the end */
    char *page = (char *)SC5(SYS_mmap, 0, 8192, 3, 0x22, -1);
    bool have_page = (long)page > 0 && SC2(SYS_munmap, page + 4096, 4096) == 0;
    CHECK("test page", have_page);
    char *edge = page + 4096 - 4;
    if (have_page) page[0] = 1;

    /* 4. bad pointers: ioctl */
    CHECK("TIOCGWINSZ to NULL", SC3(SYS_ioctl, fd, TIOCGWINSZ, 0) == -C3_EFAULT);
    CHECK("TIOCGWINSZ to an unmapped address", SC3(SYS_ioctl, fd, TIOCGWINSZ, UNMAPPED) == -C3_EFAULT);
    CHECK("TIOCGWINSZ to kernel memory", SC3(SYS_ioctl, fd, TIOCGWINSZ, KERNEL_ADDR) == -C3_EFAULT);
    CHECK("TIOCGWINSZ across the end of a mapping", !have_page || SC3(SYS_ioctl, fd, TIOCGWINSZ, edge) == -C3_EFAULT);
    CHECK("TIOCSWINSZ from NULL", SC3(SYS_ioctl, fd, TIOCSWINSZ, 0) == -C3_EFAULT);
    CHECK("TIOCSWINSZ from kernel memory", SC3(SYS_ioctl, fd, TIOCSWINSZ, KERNEL_ADDR) == -C3_EFAULT);
    CHECK("TIOCSWINSZ across the end of a mapping", !have_page || SC3(SYS_ioctl, fd, TIOCSWINSZ, edge) == -C3_EFAULT);
    CHECK("size survives the bad calls", SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 132 && ws.ws_row == 43);
    CHECK("PTY_IOC_SPAWN with an unmapped line", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, UNMAPPED) == -C3_EFAULT);
    CHECK("PTY_IOC_SPAWN with a kernel address", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, KERNEL_ADDR) == -C3_EFAULT);
    if (have_page) memset(page + 4096 - 16, 'x', 16);       /* a string that runs off the end of the mapping */
    r = have_page ? SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, page + 4096 - 16) : -C3_EFAULT;
    CHECK("PTY_IOC_SPAWN with an unterminated line", r == -C3_EFAULT);

    /* 4. non-blocking write and bad pointers: write (no session yet, so nothing takes the keys) */
    CHECK("write from NULL", SC3(SYS_write, fd, 0, 4) == -C3_EFAULT);
    CHECK("write from kernel memory", SC3(SYS_write, fd, KERNEL_ADDR, 4) == -C3_EFAULT);
    r = have_page ? SC3(SYS_write, fd, edge, 64) : 4;
    CHECK("write across the end of a mapping takes the mapped part", r == 4);
    memset(buf, 'k', sizeof(buf));
    r = SC3(SYS_write, fd, buf, sizeof(buf));
    CHECK("write takes what fits in the key buffer", r > 0 && r < (long)sizeof(buf));
    CHECK("write returns EAGAIN when the key buffer is full", SC3(SYS_write, fd, buf, 16) == -C3_EAGAIN);
    CHECK("write with a huge length and a full buffer", SC3(SYS_write, fd, buf, 1ul << 40) == -C3_EAGAIN);
    CHECK("read with nothing to read", pread(fd, buf, sizeof(buf), 0) == -C3_EAGAIN);
    CHECK("read waits for its timeout", ({ uint32_t t0 = millis(); long x = pread(fd, buf, 16, 200); uint32_t dt = millis() - t0; x == -C3_EAGAIN && dt >= 180 && dt < 1000; }));
    SC1(SYS_close, fd);
    CHECK("calls on a closed fd", pread(fd, buf, 16, 0) == -C3_EBADF && SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == -C3_EBADF);
    CHECK("SYS_PTY_READ on a file descriptor that is not a pty", pread(1, buf, 16, 0) == -C3_EBADF);

    /* 4. bad pointers: read, with a shell that has output waiting each time */
    fd = (int)SC0(SYS_PTY_OPEN);
    CHECK("open again", fd >= 0);
    CHECK("spawn a shell", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, 0) > 0);
    CHECK("second spawn is refused", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, 0) == -C3_EAGAIN);
    CHECK("shell prompt arrives", expect(fd, "# ", buf, sizeof(buf), 5000));
    /* each bad read finds output waiting and must leave it where it is */
    while (pread(fd, buf, sizeof(buf), 200) > 0) { }
    SC3(SYS_write, fd, "HIGHLIGHT=0\r", 12);              /* the echo below is compared byte for byte */
    CHECK("colours switched off", expect(fd, "# ", buf, sizeof(buf), 5000));
    while (pread(fd, buf, sizeof(buf), 200) > 0) { }
    SC3(SYS_write, fd, "echo mark-$((40+2))\r", 20);
    sleep_ms(500);
    CHECK("read to NULL", pread(fd, 0, 64, 0) == -C3_EFAULT);
    CHECK("read to an unmapped address", pread(fd, (void *)UNMAPPED, 64, 0) == -C3_EFAULT);
    CHECK("read to kernel memory", pread(fd, (void *)KERNEL_ADDR, 64, 0) == -C3_EFAULT);
    CHECK("plain read() to kernel memory", SC3(SYS_read, fd, KERNEL_ADDR, 64) == -C3_EFAULT);
    CHECK("plain read() to NULL", SC3(SYS_read, fd, 0, 64) == -C3_EFAULT);
    int len = 0;
    if (have_page) {
        r = pread(fd, edge, 64, 0);
        CHECK("read across the end of a mapping fills the mapped part", r == 4);
        if (r == 4) { memcpy(buf, edge, 4); len = 4; }
    }
    r = pread(fd, buf + len, 1ul << 40, 0);
    CHECK("read with a huge length returns what there is", r > 0 && r < (long)sizeof(buf) - len);
    if (r > 0) len += (int)r;
    buf[len] = 0;
    CHECK("no output was lost in the bad reads", !strncmp(buf, "echo mark-$((40+2))\r\nmark-42\r\n", 30));
    SC3(SYS_write, fd, "echo still-$((40+2))-works\r", 27);
    bool alive = expect(fd, "still-", buf, sizeof(buf), 5000);
    CHECK("the pty still works after the bad calls", alive);
    SC1(SYS_close, fd);

    /* 2. blocking read(), end of the session */
    fd = (int)SC0(SYS_PTY_OPEN);
    CHECK("open a third time", fd >= 0);
    CHECK("spawn a command", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, "sleep 1; echo late") > 0);
    uint32_t t0 = millis();
    r = SC3(SYS_read, fd, buf, sizeof(buf) - 1);
    uint32_t dt = millis() - t0;
    buf[r > 0 ? r : 0] = 0;
    CHECK("read() blocks until there is output", r > 0 && dt >= 800 && strstr(buf, "late") != NULL);
    while ((r = SC3(SYS_read, fd, buf, sizeof(buf))) > 0) { }
    CHECK("read() returns 0 after the session ended", r == 0);
    CHECK("SYS_PTY_READ returns 0 after the session ended", pread(fd, buf, sizeof(buf), 100) == 0);
    SC1(SYS_close, fd);

    folders();

    /* nothing leaks: there are only 4 ptys */
    int opened = 0;
    for (int i = 0; i < 40; i++) {
        fd = (int)SC0(SYS_PTY_OPEN);
        if (fd < 0) break;
        if (i & 1) SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, 0);
        SC1(SYS_close, fd);
        opened++;
    }
    CHECK("40 ptys opened and closed one after the other", opened == 40);
    int fds[6], n = 0;
    while (n < 6 && (fds[n] = (int)SC0(SYS_PTY_OPEN)) >= 0) n++;
    CHECK("the fifth pty at once is refused with ENOMEM", n == 4 && fds[4] == -C3_ENOMEM);
    if (n != 4) printf("  %d ptys could be opened, then %d\n", n, fds[n < 6 ? n : 5]);
    /* left open on purpose: the end of the process must release them */
    printf("%s\n", bad ? "FAILED" : "all pty tests passed");
    return bad;
}

/* A slot that is taken again at once, while the session before it is being ended at every stage of its start:
 * the new session runs its own command and sees nothing of the old one. Needs a kernel in which a task can be
 * killed while it is inside the file system (postponed kills): without them this can leave the file system
 * locked for ever, which is not the pty's doing. */
static int reuse(void)
{
    char buf[512];
    long r = 0;
    int fd;
    bool fresh = true;
    for (int i = 0; i < 24 && fresh; i++) {
        fd = (int)SC0(SYS_PTY_OPEN);
        fresh = fd >= 0 && SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, "echo old-line-of-the-last-session; sleep 3; echo old-again") > 0;
        if (i % 3) sleep_ms((unsigned)(i * 2));
        SC1(SYS_close, fd);
        fd = (int)SC0(SYS_PTY_OPEN);
        fresh = fresh && fd >= 0 && SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, "echo new-line") > 0;
        int len = 0;
        while (fresh && len < (int)sizeof(buf) - 1 && (r = pread(fd, buf + len, sizeof(buf) - 1 - (unsigned)len, 3000)) > 0) len += (int)r;
        buf[len] = 0;
        fresh = fresh && r == 0 && strstr(buf, "new-line") && !strstr(buf, "old");
        if (!fresh) printf("  round %d: %ld \"%s\"\n", i, r, buf);
        SC1(SYS_close, fd);
    }
    CHECK("24 sessions closed at once, each slot reused cleanly", fresh);
    printf("%s\n", bad ? "FAILED" : "all pty reuse tests passed");
    return bad;
}

/* One of several copies that run at the same time (on several cores where there are): open, resize, start
 * a command, read its output to the end, close, again and again. Every round checks that the pty it holds is
 * its own: the size it set, and the output of its own command and nobody else's. The slots are shared by
 * all copies, so a pty that leaks into another, or a slot handed out twice, shows here. */
static int churn(int id, int rounds)
{
    char buf[256], cmd[64], want[32];
    int done = 0, busy = 0;
    for (int i = 0; i < rounds && !bad; i++) {
        int fd = (int)SC0(SYS_PTY_OPEN);
        if (fd == -C3_ENOMEM && busy++ < 2000) { sleep_ms(5); i--; continue; }      /* all four are in use */
        if (fd < 0) { printf("churn %d: round %d: open %d\n", id, i, fd); bad++; break; }
        struct winsize ws = { (uint16_t)(20 + id), (uint16_t)(100 + id * 10 + i % 7), 0, 0 }, got = { 0, 0, 0, 0 };
        ksnprintf(want, sizeof(want), "copy-%d-round-%d-end", id, i);
        ksnprintf(cmd, sizeof(cmd), "echo %s", want);
        bool ok = SC3(SYS_ioctl, fd, TIOCSWINSZ, &ws) == 0 && SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, cmd) > 0;
        ok = ok && SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, cmd) == -C3_EAGAIN;           /* one session per pty */
        int len = 0;
        long r = 0;
        while (ok && len < (int)sizeof(buf) - 1 && (r = pread(fd, buf + len, sizeof(buf) - 1 - (unsigned)len, 5000)) > 0) len += (int)r;
        buf[len] = 0;
        ok = ok && r == 0 && strstr(buf, want) && !strstr(buf + (strstr(buf, want) - buf) + strlen(want), "copy-");
        ok = ok && SC3(SYS_ioctl, fd, TIOCGWINSZ, &got) == 0 && got.ws_col == ws.ws_col && got.ws_row == ws.ws_row;
        if (!ok) { printf("churn %d: round %d: read %ld, size %dx%d, output \"%s\"\n", id, i, r, got.ws_col, got.ws_row, buf); bad++; }
        SC1(SYS_close, fd);
        done++;
    }
    printf("churn %d: %s after %d rounds\n", id, bad ? "FAILED" : "ok", done);
    return bad;
}

/* What a program without the "system" permission gets. The kernel's test call takes the permission away
 * after the pty was opened, which is also the case of a master fd that came from a privileged process. */
static int deny(void)
{
    char buf[64];
    struct winsize ws;
    int fd = (int)SC0(SYS_PTY_OPEN);
    CHECK("open as a system app", fd >= 0);
    long r = SC1(SYS_PTY_TEST, PTY_TEST_UNPRIV);
    if (r) { printf("this kernel was not built with -DPTY_TEST (%ld)\nFAILED\n", r); return 1; }
    CHECK("SYS_PTY_OPEN without the permission: EACCES", SC0(SYS_PTY_OPEN) == -C3_EACCES);
    CHECK("PTY_IOC_SPAWN on a pty opened before: EACCES", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, 0) == -C3_EACCES);
    CHECK("PTY_IOC_SPAWN with a command line: EACCES", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, "echo no") == -C3_EACCES);
    CHECK("PTY_IOC_SPAWN with a bad line: EACCES before the line is read", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, UNMAPPED) == -C3_EACCES);
    CHECK("PTY_IOC_SPAWN_IN: EACCES before the folder is read", SC3(SYS_ioctl, fd, PTY_IOC_SPAWN_IN, UNMAPPED) == -C3_EACCES);
    CHECK("no session was started", pread(fd, buf, sizeof(buf), 300) == -C3_EAGAIN);
    CHECK("the other calls still work on that fd", SC3(SYS_ioctl, fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 80 && SC3(SYS_write, fd, "x", 1) == 1);
    bool again = true;
    for (int i = 0; i < 20; i++) again &= SC0(SYS_PTY_OPEN) == -C3_EACCES;
    CHECK("20 more refused opens", again);
    /* fd is left open: the system-app run that follows finds all 4 ptys free only if nothing leaked */
    printf("%s\n", bad ? "FAILED" : "all pty permission tests passed");
    return bad;
}

/* ---- clipboard helpers for the Terminal's copy and paste tests ----
 * Only the app with the focused window may use the clipboard, so the two calls below are made while a small
 * window of this program is open: a new window gets the focus, and closing it gives the focus back. */
static int take_focus(void)
{
    int w = win_create("ptytest", 160, 60);
    if (w < 0) printf("cannot open a window: the clipboard needs the focus\n");
    return w;
}
#define CLIP_LINE 70            /* with the newline; cat reads lines of up to 128 characters */

static void clip_line(char *out, int i)
{
    ksnprintf(out, 8, "%04d:", i);
    for (int k = 5; k < CLIP_LINE - 1; k++) out[k] = (char)('!' + (i * 7 + k * 3) % 94);     /* every printable character */
    out[CLIP_LINE - 1] = '\n';
}

static int clipset(int lines)
{
    char *text = malloc((size_t)lines * CLIP_LINE);
    if (!text) return 1;
    for (int i = 0; i < lines; i++) clip_line(text + i * CLIP_LINE, i);
    int w = take_focus();
    if (w < 0) return 1;
    long r = SC2(C3_clip_set, text, lines * CLIP_LINE);
    win_close(w);
    printf("clipboard set: %d lines, %d bytes (%ld)\n", lines, lines * CLIP_LINE, r);
    return r != 0;
}

static int clipget(void)
{
    static char text[8192];
    int w = take_focus();
    if (w < 0) return 1;
    long n = SC2(C3_clip_get, text, sizeof(text) - 1);
    win_close(w);
    if (n < 0) { printf("clipboard refused (%ld)\n", n); return 1; }      /* no markers: not an empty clipboard */
    text[n] = 0;
    printf("clipboard %ld bytes\n<<<\n%s\n>>>\n", n, text);
    return 0;
}

static int filecheck(const char *path, int lines)
{
    char want[CLIP_LINE], got[CLIP_LINE];
    int fd = vfs_open(path, VO_READ), i = 0, extra;
    if (fd < 0) { printf("cannot open %s\n", path); return 1; }
    for (; i < lines; i++) {
        clip_line(want, i);
        int n = vfs_read(fd, got, CLIP_LINE);
        if (n != CLIP_LINE || memcmp(want, got, CLIP_LINE)) {
            got[n > 0 ? n - 1 : 0] = 0; want[CLIP_LINE - 1] = 0;
            printf("file differs in line %d (%d bytes read)\n  want %s\n  got  %s\n", i, n, want, got);
            vfs_close(fd);
            return 1;
        }
    }
    extra = vfs_read(fd, got, CLIP_LINE);
    vfs_close(fd);
    if (extra > 0) { printf("file has more than %d lines\n", lines); return 1; }
    printf("file matches: %d lines, %d bytes\n", lines, lines * CLIP_LINE);
    return 0;
}

/* "ptytest title <line>": a shell on a pty runs the line; every title it set (ESC ] 2 ; title BEL) is printed,
 * one per line, for tests/cases/29_tab_title.py */
static int title(const char *line)
{
    static char out[4096];
    int fd = (int)SC0(SYS_PTY_OPEN), len = 0;
    if (fd < 0 || SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, 0) < 0) { printf("cannot start\n"); return 1; }
    expect(fd, "# ", out, sizeof(out), 5000);
    len = (int)strlen(out);
    SC3(SYS_write, fd, line, strlen(line));
    SC3(SYS_write, fd, "\r", 1);
    for (uint32_t end = millis() + 2000; (int32_t)(end - millis()) > 0 && len < (int)sizeof(out) - 1; ) {
        long r = pread(fd, out + len, (unsigned long)(sizeof(out) - 1 - len), 100);
        if (r > 0) len += (int)r;
    }
    out[len] = 0;
    for (char *p = out; (p = strstr(p, "\x1b]2;")); ) {
        char *s = p + 4, *bel = strchr(s, 7);
        if (!bel) break;
        *bel = 0;
        printf("title: %s\n", s);
        p = bel + 1;
    }
    SC1(SYS_close, fd);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "deny")) return deny();
    if (!strcmp(mode, "title") && argc > 2) return title(argv[2]);
    if (!strcmp(mode, "reuse")) return reuse();
    if (!strcmp(mode, "churn") && argc > 3) return churn(atoi(argv[2]), atoi(argv[3]));
    if (!strcmp(mode, "clipset") && argc > 2) return clipset(atoi(argv[2]));
    if (!strcmp(mode, "clipget")) return clipget();
    if (!strcmp(mode, "filecheck") && argc > 3) return filecheck(argv[2], atoi(argv[3]));
    if (!strcmp(mode, "size")) {
        char line[64];
        struct winsize ws = { 0, 0, 0, 0 };
        long io = SC3(SYS_ioctl, 0, TIOCGWINSZ, &ws), t = SC1(SYS_PTY_TEST, PTY_TEST_TTYSIZE);
        int n = ksnprintf(line, sizeof(line), "ioctl %ld %dx%d pty %ldx%ld\n", io, ws.ws_col, ws.ws_row, t < 0 ? t : t >> 16, t < 0 ? t : t & 0xFFFF);
        if (argc > 2) return file_write(argv[2], line, n) < 0;     /* not with ">": a redirected program has no terminal */
        printf("%s", line);
        return 0;
    }
    if (!strcmp(mode, "block")) {
        char buf[256];
        long fd = SC0(SYS_PTY_OPEN);
        if (fd < 0 || SC3(SYS_ioctl, fd, PTY_IOC_SPAWN, 0) < 0) { printf("cannot start\n"); return 1; }
        printf("blocking in read()\n");
        for (;;) if (SC3(SYS_read, fd, buf, sizeof(buf)) <= 0) break;
        printf("read() returned\n");
        return 0;
    }
    return test();
}
