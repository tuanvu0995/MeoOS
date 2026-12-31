/* TEST CODE, only in kernels built with `make TESTS=1` (-DC3_TESTS): the shell command `proctest`, which
 * drives the kernel's interface for starting processes (proc_spawn, struct proc_start, task_wait, the exit
 * record) from tools/proc-test.py. It uses the test program chello (user/tests). Empty in a normal build. */
#ifdef C3_TESTS
#include "c3os.h"
#include "proc.h"
#include "sandbox.h"
#include "page.h"
#include "pagecache.h"
#include "pipe.h"
#include "../fs/vfs_locked.h"

bool win_test_close_click(int owner);      /* gui/compositor.c, TESTS build */
void page_test_damage(void);              /* proc/page.c, TESTS build */

static const char *const reasons[] = { "normal", "fault", "killed", "limit", "nostart" };

/* "proctest exitkill": the process to hold in the middle of freeing its memory */
static volatile int hold_pid;
static volatile bool held;

void mm_test_teardown(void)
{
    if (current_task->id != hold_pid) return;
    hold_pid = 0;
    held = true;
    task_sleep(50);                 /* the kill comes now */
}

/* Start chello with these arguments, wait for it and print how it ended */
static int run(struct tty *t, const struct proc_start *st, int kill_after_ms, int argc, char **argv)
{
    uint32_t serial = 0;
    struct task_exit how = { 0, 0, 0 };
    int pid = proc_spawn("chello", argc, argv, st, t, &serial);
    if (pid < 0) { printf("proctest: spawn failed (%d)\n", pid); return 1; }
    if (kill_after_ms) { task_sleep((uint32_t)kill_after_ms); task_kill(pid); }
    int r = task_wait(pid, serial, &how, 60000);
    printf("proctest: wait %d reason %s code %d addr %p\n", r, how.reason < 5 ? reasons[how.reason] : "?", how.code,
           (void *)(uintptr_t)how.addr);
    return r;
}

/* ends after a few turns of the scheduler, so that a waiter meets it in every state */
static void short_task(void *arg)
{
    for (uintptr_t n = (uintptr_t)arg; n; n--) task_yield();
}

/* runs a process in its own task and goes on living */
static void host_task(void *arg)
{
    char *argv[] = { "chello", "exit", "7" };
    proc_exec("chello", 3, argv);
    *(volatile bool *)arg = true;
    task_sleep(60000);
}

static void waiter_sleep(void *arg) { task_sleep(60000); }

static void waiter_task(void *arg)
{
    const uint32_t *target = arg;       /* pid, serial */
    task_wait((int)target[0], target[1], NULL, 0);
}

/* ---- the developer mark (tools/devmark-test.py) ---- */
/* The test program devprobe of the system image as a file of the disk */
static int put_devprobe(const char *path)
{
    const struct sysapp *sa = sysimg_find("devprobe");
    uint8_t *buf = sa ? kmalloc(PAGE_SIZE) : NULL;
    if (!buf) return -1;
    int fd = vfs_create(path, VO_WRITE | VO_CREAT | VO_TRUNC, 0755);
    int r = fd < 0 ? fd : 0;
    uint64_t size = (uint64_t)(sa->end - sa->start);
    for (uint64_t off = 0; !r && off < size; off += PAGE_SIZE) {
        uint32_t n = size - off < PAGE_SIZE ? (uint32_t)(size - off) : PAGE_SIZE;
        if (sysimg_read(sa, off, buf, n) || vfs_write(fd, buf, n) != (int)n) r = -1;
    }
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
    return r ? -1 : 0;
}

/* devsh: a command line as an interactive session of user uid runs it, with the mark if the switch gives it. The
 * line runs as with "sh -c" but in this session, so that commands, pipelines and "&" are the shell's own. */
static int dev_shell(struct tty *t, int uid, char *line, bool as_service)
{
    uint16_t was_uid = current_task->uid, was_gid = current_task->gid, was_dev = current_task->dev_uid;
    current_task->uid = current_task->gid = (uint16_t)uid;
    task_developer_session();
    int r = 0;
    if (as_service) {                       /* what init and cron start never has the mark */
        uint32_t serial = 0;
        int pid = shell_spawn_serial(line, t, "devjob", &serial);
        while (pid >= 0 && task_alive(pid, serial)) task_sleep(20);
    } else {
        r = shell_exec(t, line);
    }
    current_task->uid = was_uid;
    current_task->gid = was_gid;
    current_task->dev_uid = was_dev;
    return r;
}

APP_STACK(proctest, "<case>", "test: start processes from the kernel (TESTS build only)", 16384)
{
    struct tty *t = current_task->tty;
    struct proc_start st = { .uid = -1, .gid = -1 };
    const char *c = argc > 1 ? argv[1] : "";
    char *hello[] = { "chello", "spawned" }, *exit7[] = { "chello", "exit", "7" }, *crash[] = { "chello", "crash" };
    char *nap[] = { "chello", "sleep", "30000" }, *hog[] = { "chello", "hog" }, *env[] = { "chello", "env", "C3_TEST" };
    if (!strcmp(c, "devswitch") && argc > 3 && !current_task->uid) {     /* the sandbox's switch, without its question */
        uint32_t uid = 0;
        return !parse_u32(argv[2], &uid) || sbx_set_developer((int)uid, !strcmp(argv[3], "on"));
    }
    if (!strcmp(c, "devput") && argc > 2) return current_task->uid ? 1 : put_devprobe(argv[2]) ? 1 : 0;
    if ((!strcmp(c, "devsh") || !strcmp(c, "devjob")) && argc > 3 && !current_task->uid) {
        uint32_t uid = 0;
        if (!parse_u32(argv[2], &uid)) return 1;
        return dev_shell(t, (int)uid, argv[3], c[3] == 'j');
    }
    if (!strcmp(c, "hello")) return run(t, NULL, 0, 2, hello);
    if (!strcmp(c, "exit7")) return run(t, NULL, 0, 3, exit7);
    if (!strcmp(c, "fault")) return run(t, NULL, 0, 2, crash);
    if (!strcmp(c, "kill")) return run(t, NULL, 300, 3, nap);
    if (!strcmp(c, "limit")) { st.mem_max = 2048; return run(t, &st, 0, 2, hog); }             /* 8 MB */
    if (!strcmp(c, "nostart")) { st.stdio[1] = "/no-such-folder/out.txt"; return run(t, &st, 0, 2, hello); }
    if (!strcmp(c, "e2big")) {          /* one argument too many: refused before anything is started */
        static char *many[PROC_ARGS_MAX + 1];
        for (int i = 0; i <= PROC_ARGS_MAX; i++) many[i] = "x";
        printf("proctest: %d arguments give %d and %d\n", PROC_ARGS_MAX + 1, proc_exec("chello", PROC_ARGS_MAX + 1, many),
               proc_spawn("chello", PROC_ARGS_MAX + 1, many, NULL, t, NULL));
        return 0;
    }
    if (!strcmp(c, "fdmode")) {         /* the file checks of chello, as a user who is not root */
        char *fdmode[] = { "chello", "fdmode" };
        st.uid = st.gid = 1000;
        return run(t, &st, 0, 2, fdmode);
    }
    if (!strcmp(c, "as") && argc > 3) {       /* "chello env <NAME>" as the user with this id */
        char *env_of[] = { "chello", "env", argv[3] };
        st.uid = st.gid = atoi(argv[2]);
        return run(t, &st, 0, 3, env_of);
    }
    if (!strcmp(c, "holdgroups")) {     /* pgrptest hold, as a user who is not root */
        char *hold[] = { "pgrptest", "hold" };
        uint32_t serial = 0;
        struct task_exit how;
        st.uid = st.gid = 1000;
        int pid = proc_spawn("pgrptest", 2, hold, &st, t, &serial);
        return pid < 0 ? 1 : task_wait(pid, serial, &how, 120000);
    }
    if (!strcmp(c, "killcheck")) {      /* a user's kill: own process yes, root's task no, init never */
        char own_pid[8], other_pid[8];
        struct proc_start user = { .uid = 1000, .gid = 1000 };
        uint32_t serial = 0;
        int own = proc_spawn("chello", 3, nap, &user, t, &serial), other = proc_spawn("chello", 3, nap, NULL, t, NULL);
        if (own < 0 || other < 0) return 1;
        ksnprintf(own_pid, sizeof(own_pid), "%d", own);
        ksnprintf(other_pid, sizeof(other_pid), "%d", other);
        char *check[] = { "chello", "killcheck", own_pid, other_pid };
        task_sleep(300);
        run(t, &user, 0, 4, check);
        struct task_exit how = { 0, 0, 0 };
        int r = task_wait(own, serial, &how, 10000);
        printf("proctest: own wait %d reason %s, other alive %d\n", r, how.reason < 5 ? reasons[how.reason] : "?",
               task_alive(other, tasks[other].serial));
        task_kill(other);
        return 0;
    }
    if (!strcmp(c, "pagedamage")) {     /* run by hand or last in a test: the kernel stops */
        page_test_damage();
        printf("proctest: a damaged free list was not noticed\n");
        return 1;
    }
    if (!strcmp(c, "pagebench")) {      /* page_alloc(1) from an empty pool to a nearly full one, and at the end */
        void *chain = NULL, *page;
        uint32_t total, free_kb, n = 0, high = 0;
        page_stats(&total, &free_kb);
        uint64_t t0 = platform_time_us();
        while (free_kb / 4 > n + 1024 && (page = page_alloc(1))) {
            *(void **)page = chain;
            chain = page;
            n++;
            high += virt_to_phys(page) >= 0x100000000ull;
        }
        uint64_t t1 = platform_time_us();
        for (int i = 0; i < 20000; i++) {           /* one page given back and taken again, the pool almost full */
            page = chain;
            chain = *(void **)page;
            page_free(page);
            if (!(page = page_alloc(1))) return 1;
            *(void **)page = chain;
            chain = page;
        }
        uint64_t t2 = platform_time_us();
        while (chain) { page = chain; chain = *(void **)page; page_free(page); }
        uint64_t t3 = platform_time_us();
        uint32_t after;
        page_stats(&total, &after);
        printf("proctest: pagebench %u pages of %u: fill %u ms, 20000 more %u ms, free %u ms, lost %d KB\n", (unsigned)n,
               (unsigned)(total / 4), (unsigned)((t1 - t0) / 1000), (unsigned)((t2 - t1) / 1000),
               (unsigned)((t3 - t2) / 1000), (int)(free_kb - after));
        printf("proctest: pagebench %u pages above 4 GB\n", (unsigned)high);
        return 0;
    }
    if (!strcmp(c, "nogid")) { st.uid = 0; return run(t, &st, 0, 2, hello); }   /* a uid needs its gid: not started */
    if (!strcmp(c, "start")) {          /* output into a file, an environment string, a working directory, a label */
        char text[160] = "";
        st.stdio[1] = st.stdio[2] = "/tmp/proctest.out";
        st.env[0] = "C3_TEST=from-the-starter";
        st.cwd = "/tmp";
        st.label = "test-label";
        vfs_remove("/tmp/proctest.out");
        run(t, &st, 0, 3, env);
        int n = file_read("/tmp/proctest.out", text, sizeof(text) - 1);
        printf("proctest: file has %d bytes: %s", n, n > 0 ? text : "\n");
        return 0;
    }
    if (!strcmp(c, "waiters")) {        /* waiters that are killed must give their table entries back */
        uint32_t target[2] = { 0, 0 };
        int helper[8], pid = proc_spawn("chello", 3, nap, NULL, t, &target[1]);
        if (pid < 0) return 1;
        target[0] = (uint32_t)pid;
        for (int i = 0; i < 8; i++) helper[i] = task_create("waiter", waiter_task, target, 4096, 2, t);
        task_sleep(200);                /* all eight are inside task_wait now: the table is full */
        int full = task_wait(pid, target[1], NULL, 50);
        for (int i = 0; i < 8; i++) task_kill(helper[i]);
        int after = task_wait(pid, target[1], NULL, 50);
        task_kill(pid);
        struct task_exit how = { 0, 0, 0 };
        int end = task_wait(pid, target[1], &how, 10000);
        printf("proctest: table full %d, after the waiters were killed %d, end %d reason %s\n", full, after, end,
               how.reason < 5 ? reasons[how.reason] : "?");
        return 0;
    }
    if (!strcmp(c, "full") || !strcmp(c, "fullbg")) {
        /* Every task slot holds a dead task: a process (full) and a background job (fullbg) must still find
         * room. Filled with living tasks first and ended together, with interrupts masked: the reaper collects
         * dead tasks as they come and would never let the table fill up with them one by one. */
        int made = 0, nfree = 0, id[MAX_TASKS];
        while (made < MAX_TASKS && (id[made] = task_create("dead", waiter_sleep, NULL, 2048, 1, t)) >= 0) made++;
        irq_state_t f = arch_irq_save();
        for (int i = 0; i < made; i++) task_kill(id[i]);
        for (int i = 1; i < MAX_TASKS; i++) nfree += tasks[i].state == T_FREE;
        arch_irq_restore(f);
        uint32_t serial = 0;
        int job = c[4] ? shell_spawn_serial("true", t, "job", &serial) : 0;     /* at once: nothing is collected yet */
        if (nfree) printf("proctest: %d slots are free, the table was not full\n", nfree);
        else printf("proctest: %d dead tasks fill the table\n", made);
        if (!c[4]) return run(t, NULL, 0, 2, hello);
        printf("proctest: background job %s\n", job > 0 ? "started" : "refused");
        return 0;
    }
    if (!strcmp(c, "race")) {           /* waiting for ever for tasks while they end: no wake-up may be lost */
        int ok = 0;
        for (int i = 0; i < 300; i++) {
            int id = task_create("short", short_task, (void *)(uintptr_t)(i % 7), 2048, 1 + i % 3, t);
            if (id < 0) break;
            struct task_exit how = { 0, 0, 0 };
            ok += task_wait(id, tasks[id].serial, &how, 0) == 0 && how.reason == EXIT_NORMAL;
        }
        printf("proctest: %d of 300 short tasks waited for\n", ok);
        return 0;
    }
    if (!strcmp(c, "stale")) {          /* a serial kept from a task whose slot has another task by now */
        int old = task_create("short", short_task, NULL, 2048, 2, t);
        if (old < 0) return 1;
        uint32_t serial = tasks[old].serial;
        task_wait(old, serial, NULL, 0);
        int id = task_create("sleeper", waiter_sleep, NULL, 2048, 2, t);
        if (id < 0) return 1;
        int stale = task_kill_serial(old, serial), gone = task_wait(old, serial, NULL, 10);
        bool alive = task_alive(id, tasks[id].serial);
        int own = task_kill_serial(id, tasks[id].serial);
        printf("proctest: same slot %d, stale kill %d wait %d, other alive %d, own kill %d, essential %d\n", id == old,
               stale, gone, alive, own, task_kill_serial(1, tasks[1].serial));
        return 0;
    }
    if (!strcmp(c, "forceclose") && argc > 2) {     /* two clicks on the close button of a window nobody serves */
        char *stuck[] = { "chello", argv[2] };
        uint32_t serial = 0;
        int id = proc_spawn("chello", 2, stuck, NULL, t, &serial);
        if (id < 0) return 1;
        bool clicked = false;
        for (int i = 0; i < 500 && !(clicked = win_test_close_click(id)); i++) task_sleep(20);
        task_sleep(500);
        bool stays = task_alive(id, serial);        /* one request ends nothing */
        task_sleep(1800);
        win_test_close_click(id);
        struct task_exit how = { 0, 0, 0 };
        int r = task_wait(id, serial, &how, 10000);
        printf("proctest: clicked %d, alive after one %d, wait %d reason %s, window left %d\n", clicked, stays, r,
               how.reason < 5 ? reasons[how.reason] : "?", win_test_close_click(id));
        if (r) task_kill(id);
        return 0;
    }
    if (!strcmp(c, "heap")) {           /* sizes that would wrap or be cut to 32 bits are refused */
        volatile size_t huge = (size_t)-1, wide = (size_t)1 << 32;     /* volatile: not judged by the compiler */
        char *keep = kmalloc(64), *after;
        if (!keep) return 1;
        strlcpy(keep, "still here", 64);
        int refused = !kmalloc(huge) + !kmalloc(huge - 8) + !kmalloc(wide) + !kmalloc(wide + 64) + !kcalloc(huge / 2, 4)
                      + !kcalloc(wide, 1) + !krealloc(keep, huge) + !krealloc(keep, wide + 64);
        after = kmalloc(1000);
        printf("proctest: %d of 8 refused, block %s, heap %s\n", refused, !strcmp(keep, "still here") ? "kept" : "lost",
               after ? "works" : "broken");
        kfree(after);
        kfree(keep);
        return 0;
    }
    if (!strcmp(c, "exitkill")) {       /* killed while it takes its own address space down */
        /* Each round holds the process half way through freeing its memory (mm_test_teardown) and kills it
         * there: a task that did end in that place would have its memory freed a second time. */
        char *stain[] = { "chello", "stain", "40" };
        int hit = 0, lost = 0, round;
        for (round = 0; round < 30; round++) {
            uint32_t total, before, now, serial = 0;
            page_stats(&total, &before);
            held = false;
            int id = proc_spawn("chello", 3, stain, NULL, t, &serial);
            if (id < 0) break;
            hold_pid = id;              /* it runs long enough for this: it touches 40 MB first */
            for (int i = 0; i < 60000 && !held && task_alive(id, serial); i++) task_sleep(1);
            hit += held && task_kill_serial(id, serial) == 0;
            hold_pid = 0;
            if (task_wait(id, serial, NULL, 60000)) break;
            page_stats(&total, &now);
            lost += now != before;
        }
        printf("proctest: %d kills of %d hit a process that was ending, pages lost in %d rounds\n", hit, round, lost);
        return 0;
    }
    if (!strcmp(c, "host")) {           /* a kill after a process of the task is over is what the record says */
        volatile bool done = false;
        int id = task_create("host", host_task, (void *)&done, 16384, 2, t);
        if (id < 0) return 1;
        uint32_t serial = tasks[id].serial;
        for (int i = 0; i < 1000 && !done; i++) task_sleep(10);
        task_kill(id);
        struct task_exit how = { 0, 0, 0 };
        int r = task_wait(id, serial, &how, 10000);
        printf("proctest: host %d wait %d reason %s code %d\n", done, r, how.reason < 5 ? reasons[how.reason] : "?", how.code);
        return 0;
    }
    return USAGE;
}
/* ---- a shared object to map (struct vma_ops), for user/tests/threadtest.c ----
 * Its page() sleeps, so that another thread can change the range while a page is being fetched. */
static int object_refs, object_asked;

static void *object_page(void *obj, uint64_t off)
{
    object_asked++;
    task_sleep(300);
    uint32_t *page = page_alloc(1);
    if (page) page[0] = 0xc3c30000u + (uint32_t)(off / PAGE_SIZE);
    return page;
}

static void object_ref(void *obj)   { __atomic_add_fetch(&object_refs, 1, __ATOMIC_SEQ_CST); }
static void object_unref(void *obj) { __atomic_add_fetch(&object_refs, -1, __ATOMIC_SEQ_CST); }
static const struct vma_ops object_ops = { object_page, object_ref, object_unref };

/* loadertest (user/tests): whether the folder it made may hold a dynamic linker for a system program; the sandbox's
 * own answer (perm_loader_allowed()) is for one program and one folder */
#define TEST_LOADER_FOLDER "/data/codecs/loader-test/"
static bool loader_folder_open;

bool proc_test_loader_allowed(const struct proc *p, const char *abs)
{
    return loader_folder_open && !strncmp(abs, TEST_LOADER_FOLDER, sizeof(TEST_LOADER_FOLDER) - 1);
}

/* The test program testloader of the system image as a file of the disk, at a path in that folder */
static long put_test_loader(struct proc *p, uint64_t upath)
{
    char path[64];
    long r = strncpy_from_user(p, path, upath, sizeof(path));
    if (r < 0) return r;
    const struct sysapp *sa = sysimg_find("testloader");
    if (!sa || current_task->uid || strncmp(path, TEST_LOADER_FOLDER, sizeof(TEST_LOADER_FOLDER) - 1)) return -C3_EPERM;
    uint8_t *buf = kmalloc(PAGE_SIZE);
    if (!buf) return -C3_ENOMEM;
    int fd = vfs_create(path, VO_WRITE | VO_CREAT | VO_TRUNC, 0755);
    r = fd < 0 ? fd : 0;
    uint64_t size = (uint64_t)(sa->end - sa->start);
    for (uint64_t off = 0; !r && off < size; off += PAGE_SIZE) {
        uint32_t n = size - off < PAGE_SIZE ? (uint32_t)(size - off) : PAGE_SIZE;
        if (sysimg_read(sa, off, buf, n) || vfs_write(fd, buf, n) != (int)n) r = -C3_EIO;
    }
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
    return r;
}

/* Does a pipe work whose ends are held 65536 times each, as by that many open() calls of a named pipe? */
static bool pipe_many_ends(void)
{
    enum { MORE = 65535 };                  /* besides the one of each end that a new pipe has */
    struct pipe *p = pipe_new(64);
    char c = 0;
    if (!p) return false;
    for (int i = 0; i < MORE; i++) { pipe_open(p, false); pipe_open(p, true); }
    bool ok = pipe_write(p, "x", 1, true) == 1 && pipe_read(p, &c, 1, true) == 1 && c == 'x' &&
              pipe_read(p, &c, 1, true) == -C3_EAGAIN;     /* there are writers: not the end */
    for (int i = 0; i < MORE; i++) ok &= !pipe_close(p, false) && !pipe_close(p, true);
    ok &= pipe_write(p, "y", 1, true) == 1 && pipe_read(p, &c, 1, true) == 1 && pipe_read(p, &c, 1, true) == -C3_EAGAIN;
    ok &= !pipe_close(p, false) && pipe_write(p, "z", 1, true) == -C3_EPIPE && pipe_close(p, true);
    pipe_free(p);
    return ok;
}

static long sys_test_object(struct proc *p, const uint64_t *a)
{
    if (a[0] == 13) {
        loader_folder_open = a[1] != 0;
        return 0;
    }
    if (a[0] == 14) return put_test_loader(p, a[1]);
    if (a[0] == 15) return proc_is_developer(p);
    if (a[0] == 16) return vfs_fifo_counted();
    if (a[0] == 17) return pipe_many_ends();
    if (a[0] == 1) return object_refs;
    if (a[0] == 2) return object_asked;
    if (a[0] == 3) {
        int n = 0;
        irq_state_t f = arch_irq_save();
        for (const struct uthread *u = &p->first; u; u = u->next)
            n += u->task != current_task && u->pinned && u->task->state == T_BLOCKED;
        arch_irq_restore(f);
        return n;
    }
    if (a[0] == 11) {               /* the next write-back fails with a full disk */
        pagecache_test_fail(-28);
        return 0;
    }
    if (a[0] == 9) {                /* maptest: as a process of an installed package, with or without jit */
        p->code = (uint8_t)a[1];
        return 0;
    }
    if (a[0] == 12) {               /* maptest: from here on a program of the user's, not of the system */
        p->is_system = false;
        return 0;
    }
    if (a[0] == 10) {               /* every cached page is read again from the disk: what was not written back shows */
        pagecache_test_reread();
        return 0;
    }
    bool locked = proc_mm_lock(p);
    uint64_t at = proc_mmap_find(p, 2 * PAGE_SIZE);
    long r = -C3_ENOMEM;
    object_ref(NULL);
    int prot = a[0] == 4 ? MM_R | MM_NOWRITE : MM_R | MM_W;
    if (at && vma_add_object(p, at, at + 2 * PAGE_SIZE, prot, &object_ops, &object_refs, 0)) r = (long)at;
    else object_unref(NULL);
    proc_mm_unlock(p, locked);
    return r;
}
SYSCALL(C3_test_object, PERM_NONE, sys_test_object);
#endif
