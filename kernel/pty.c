/* Pseudo-terminals (see pty.h and docs/system/pty-design.md).
 *
 * Two byte rings per pty. Everything that touches a ring or a pty's state does so with interrupts
 * off, for a few instructions at a time, so the rings can be freed while tasks still hold the slave
 * tty: they find the pty closed and return. The struct pty itself is static and never goes away.
 *
 * Blocking reads and writes wait on three semaphores. For ppoll() the pty's address is the key: it is
 * notified of output, of room for keys, and of the end of the session or of the pty (docs/system/pty-design.md,
 * "Waiting for two things"). The slave tty is the first member, so a poll on either end uses the same key. */
#include "pty.h"
#include "proc.h"
#include "shell.h"
#include "poll.h"
#include "monocypher.h"                     /* crypto_wipe(): a clear that the compiler does not remove */

enum { PTY_FREE = 0, PTY_OPEN };

struct pty {
    struct tty slave;
    uint8_t  state;
    uint8_t  gen;                   /* changes on every close: old handles stop working */
    bool     eof;                   /* the session ended */
    uint16_t cols, rows;
    uint8_t *out, *in;              /* rings: session -> master, master -> session */
    uint32_t oh, ot, ih, it;
    sem_t    out_data, out_space, in_data;
    int      owner;                 /* the task that opened it (an app's main task) */
    uint32_t owner_serial;
    int      sh_pid;                /* the session's first task */
    uint32_t sh_serial;
    char    *line;                  /* what the session starts with, CMDLINE_MAX bytes of the heap, NULL until a
                                     * session of this slot had something; "" = interactive shell in home */
    bool     in_dir;                /* line is the folder an interactive shell starts in, not a command */
    bool     developer;             /* an interactive shell of it may take the developer mark (pty_developer()) */
};

static struct pty ptys[PTY_MAX];

static int  slave_getc(struct tty *t);
static int  slave_avail(struct tty *t);
static void slave_write(struct tty *t, const char *s, int n);
static void slave_unread(struct tty *t, const char *s, int n);

/* A sleeping waiter is woken by one count; more would only make later waits return early */
static void wipe_line(struct pty *p) { if (p->line) crypto_wipe(p->line, CMDLINE_MAX); }

static void wake(sem_t *s)
{
    irq_state_t f = arch_irq_save();            /* look and post in one piece */
    if (s->count <= 0) sem_post(s);
    arch_irq_restore(f);
}

static struct pty *by_handle(int h)
{
    if (h < 0 || (h & 0xFF) >= PTY_MAX) return NULL;
    struct pty *p = &ptys[h & 0xFF];
    return p->state == PTY_OPEN && p->gen == (uint8_t)(h >> 8) ? p : NULL;
}

static bool owner_alive(const struct pty *p) { return p->state == PTY_OPEN && task_alive(p->owner, p->owner_serial); }
static bool session_alive(const struct pty *p) { return p->sh_pid > 0 && task_alive(p->sh_pid, p->sh_serial); }

/* Is a task alive that has the slave end as its terminal, directly or through the shell that started it?
 * After a hangup this is normally false at once. It stays true for a moment when a kill had to be postponed
 * (a task inside a section that must not be interrupted, where the scheduler has such sections): that task
 * still holds &p->slave, so until it is gone the slot is not given to a new session, which it could
 * otherwise read from and write to, and the command line it may be looking at is not wiped under it. */
static bool attached(const struct pty *p, int except)
{
    for (int i = 1; i < MAX_TASKS; i++) {
        if (i == except || tasks[i].state == T_FREE || tasks[i].state == T_ZOMBIE || tasks[i].state == T_ENDED) continue;
        for (int t = i, hops = 0; t && hops < MAX_TASKS; t = tasks[t].parent, hops++)
            if (tasks[t].tty == &p->slave) return true;
    }
    return false;
}

/* Hang up: free the rings, then end every task that still has the slave end as its terminal (the
 * session's shell, with it the commands it waits for, and its background jobs). May be called by
 * one of those tasks: it then ends itself last and does not return. */
static void release(struct pty *p, uint8_t gen)
{
    irq_state_t f = arch_irq_save();
    /* gen: the pty the caller looked at. Without it, a caller that was overtaken by a close and a new open
     * of the slot would hang up the new pty. */
    if (p->state != PTY_OPEN || p->gen != gen) { arch_irq_restore(f); return; }
    uint8_t *out = p->out, *in = p->in;
    int sh = session_alive(p) ? p->sh_pid : 0;
    uint32_t sh_serial = p->sh_serial;
    p->out = p->in = NULL;
    p->state = PTY_FREE;
    p->gen++;
    p->sh_pid = 0;
    arch_irq_restore(f);
    /* What was typed and shown does not stay in freed memory: nobody reaches the rings any more */
    if (out) crypto_wipe(out, PTY_OUT_SIZE);
    if (in) crypto_wipe(in, PTY_IN_SIZE);
    kfree(out);
    kfree(in);
    sem_post(&p->out_data);
    sem_post(&p->out_space);
    sem_post(&p->in_data);
    poll_notify(p);
    int me = current_task->id;
    bool self = sh == me;
    for (int i = 1; i < MAX_TASKS; i++) {
        /* looked at and ended in one piece: a task slot can end and be given to another task in between */
        f = arch_irq_save();
        if (tasks[i].tty == &p->slave) {
            if (i == me) self = true;
            else task_kill(i);
        }
        arch_irq_restore(f);
    }
    f = arch_irq_save();
    if (sh && sh != me && task_alive(sh, sh_serial)) task_kill(sh);
    arch_irq_restore(f);
    /* The session's tasks are ended: its command line goes too. If one of them lives a moment longer, the
     * next pty_open() wipes the line, and until then does not hand out this slot (see attached()).
     * Looked at and wiped in one piece, and only while the slot is still the one that was hung up here:
     * another core may have opened it again and started a session, whose line this must not erase. */
    f = arch_irq_save();
    if (p->state == PTY_FREE && p->gen == (uint8_t)(gen + 1) && !attached(p, self ? me : 0))
        wipe_line(p);
    arch_irq_restore(f);
    if (self) task_exit();
}

/* Ptys whose owner ended before it started a session (or after the session ended) have nobody left
 * to release them: collect them when the next one is opened. */
static void reap_orphans(void)
{
    for (int i = 0; i < PTY_MAX; i++) {
        struct pty *p = &ptys[i];
        irq_state_t f = arch_irq_save();
        bool orphan = p->state == PTY_OPEN && !task_alive(p->owner, p->owner_serial) && !session_alive(p);
        uint8_t gen = p->gen;
        arch_irq_restore(f);
        if (orphan) release(p, gen);
    }
}

/* A session that is killed says nothing itself: tell whoever polls its pty. Runs in the collecting task. */
static void session_ended(int id, uint32_t serial, const struct task_exit *how)
{
    for (int i = 0; i < PTY_MAX; i++)
        if (ptys[i].state == PTY_OPEN && ptys[i].sh_pid == id && ptys[i].sh_serial == serial) poll_notify(&ptys[i]);
}

/* What the master end is ready for, as POLL* bits */
unsigned pty_poll(int h)
{
    struct pty *p = by_handle(h);
    if (!p) return POLLIN | POLLHUP;
    poll_watch(p);
    unsigned r = POLLIN | POLLHUP;
    irq_state_t f = arch_irq_save();
    if (by_handle(h) == p) {
        bool ended = p->eof || (p->sh_pid && !session_alive(p));
        r = (p->ot != p->oh ? POLLIN : 0) | (p->ih - p->it < PTY_IN_SIZE ? POLLOUT : 0) | (ended ? POLLIN | POLLHUP : 0);
    }
    arch_irq_restore(f);
    return r;
}

int pty_open(void)
{
    static bool hooked;
    irq_state_t g = arch_irq_save();
    bool hook = !hooked;
    hooked = true;
    arch_irq_restore(g);
    if (hook && task_exit_hook(session_ended)) kprintf("[pty] no exit hook is free: a killed session is noticed late\n");
    reap_orphans();
    uint8_t *out = kmalloc_owner(PTY_OUT_SIZE, OWNER_KERNEL);
    uint8_t *in = kmalloc_owner(PTY_IN_SIZE, OWNER_KERNEL);
    struct pty *p = NULL;
    for (int tries = 0; out && in; tries++) {
        bool dying = false;                     /* a free slot is still held by tasks of its last session */
        irq_state_t f = arch_irq_save();
        for (int i = 0; i < PTY_MAX; i++) {
            if (ptys[i].state != PTY_FREE) continue;
            if (attached(&ptys[i], 0)) { dying = true; continue; }
            wipe_line(&ptys[i]);                            /* what release() had to leave */
            if (!p) p = &ptys[i];
        }
        if (p) {
            uint8_t gen = p->gen;
            char *line = p->line;               /* stays the slot's, wiped above */
            memset(p, 0, sizeof(*p));
            p->gen = gen;
            p->line = line;
            p->out = out;
            p->in = in;
            p->cols = 80;
            p->rows = 24;
            p->slave.getc = slave_getc;
            p->slave.avail = slave_avail;
            p->slave.write = slave_write;
            p->slave.unread = slave_unread;
            p->slave.priv = p;
            p->slave.term = &p->slave;
            p->slave.ansi = 1;
            struct task *me = current_task->app ? &tasks[current_task->app] : current_task;
            p->owner = me->id;
            p->owner_serial = me->serial;
            p->state = PTY_OPEN;
        }
        arch_irq_restore(f);
        if (p || !dying || tries == 50) break;
        task_sleep(2);                          /* they end as soon as they run: wait for that, 100 ms at most */
    }
    if (!p) { kfree(out); kfree(in); return -1; }
    return (int)(p - ptys) | (p->gen << 8);
}

void pty_close(int h)
{
    struct pty *p = by_handle(h);
    if (p) release(p, (uint8_t)(h >> 8));
}

int pty_read(int h, void *buf, int n, uint32_t timeout_ms)
{
    struct pty *p = by_handle(h);
    uint8_t *d = buf;
    if (!p || n < 0) return -1;
    for (;;) {
        int got = 0;
        bool eof;
        irq_state_t f = arch_irq_save();
        if (by_handle(h) != p) { arch_irq_restore(f); return -1; }
        while (got < n && p->ot != p->oh) d[got++] = p->out[p->ot++ % PTY_OUT_SIZE];
        eof = p->eof || (p->sh_pid && !session_alive(p));     /* ended, or was killed: nothing wakes a reader
                                                                 then, it finds out at its next look */
        arch_irq_restore(f);
        if (got) { wake(&p->out_space); return got; }
        if (eof) return -1;
        if (!timeout_ms || !n) return 0;
        sem_wait_timeout(&p->out_data, timeout_ms);
        timeout_ms = 0;
    }
}

int pty_write(int h, const void *buf, int n)
{
    struct pty *p = by_handle(h);
    const uint8_t *s = buf;
    if (!p) return -1;
    int put = 0;
    irq_state_t f = arch_irq_save();
    if (by_handle(h) == p)
        while (put < n && p->ih - p->it < PTY_IN_SIZE) p->in[p->ih++ % PTY_IN_SIZE] = s[put++];
    arch_irq_restore(f);
    if (put) {
        wake(&p->in_data);
        poll_notify(p);                         /* a program polling its terminal */
    }
    return put;
}

int pty_set_winsize(int h, int cols, int rows)
{
    struct pty *p = by_handle(h);
    if (!p || cols < 1 || rows < 1 || cols > 1000 || rows > 1000) return -1;
    /* the two numbers change together, and only on the pty that was asked for (see pty_get_winsize) */
    irq_state_t f = arch_irq_save();
    bool ok = by_handle(h) == p;
    if (ok) { p->cols = (uint16_t)cols; p->rows = (uint16_t)rows; }
    arch_irq_restore(f);
    return ok ? 0 : -1;
}

int pty_get_winsize(int h, int *cols, int *rows)
{
    struct pty *p = by_handle(h);
    if (!p) return -1;
    /* read as a pair: another core may be setting them, or have closed this pty and opened the slot again */
    irq_state_t f = arch_irq_save();
    bool ok = by_handle(h) == p;
    int c = p->cols, r = p->rows;
    arch_irq_restore(f);
    if (!ok) return -1;
    *cols = c;
    *rows = r;
    return 0;
}

struct tty *pty_slave(int h)
{
    struct pty *p = by_handle(h);
    return p ? &p->slave : NULL;
}

bool tty_winsize(struct tty *t, int *cols, int *rows)
{
    /* A command's tty is the one the shell put in front of it; the shell's own may be a redirection in front
     * of the terminal. Walk down to the pty, a few steps at most. */
    for (int depth = 0; depth < 6 && t && t->getc != slave_getc; depth++) {
        struct tty *below = t->term && t->term != t ? t->term : app_tty_under(t);
        if (!below) break;
        t = below;
    }
    if (!t || t->getc != slave_getc) return false;
    struct pty *p = t->priv;
    irq_state_t f = arch_irq_save();
    bool open = p->state == PTY_OPEN;
    int c = p->cols, r = p->rows;
    arch_irq_restore(f);
    if (!open) return false;
    *cols = c;
    *rows = r;
    return true;
}

/* ---- the session ---- */
static void session_task(void *arg)
{
    struct pty *p = arg;
    /* A pty that was closed before this task first ran could not end it (a task that has not started cannot
     * be killed), and the slot may belong to another session by now: then this is nobody's session. */
    irq_state_t f = arch_irq_save();
    bool mine = p->state == PTY_OPEN && p->sh_pid == current_task->id && p->sh_serial == current_task->serial;
    uint8_t gen = p->gen;
    arch_irq_restore(f);
    if (!mine) return;
    if (p->developer && (!p->line || !p->line[0] || p->in_dir)) task_developer_session();   /* not for a command line */
    if (!p->line || !p->line[0]) shell_run(&p->slave, true);
    else if (p->in_dir) shell_run_in(&p->slave, p->line);
    else shell_exec(&p->slave, p->line);
    /* The session is over: its line is wiped, if the pty is still this session's. (If it was hung up,
     * release() or the next pty_open() wipes it. This task may have been ended on another core and be
     * running its last instructions: it must not write to a slot without asking, in one piece, whose it is.)
     * "Is it still my pty?" and "it has ended" in one piece: between the two, another core (or another task
     * after a timer tick) could hang the pty up, and on a kernel that gives the slot out again at once the
     * end of this session would be marked on its successor. */
    f = arch_irq_save();
    mine = p->state == PTY_OPEN && p->gen == gen;
    if (mine) {
        wipe_line(p);
        p->eof = true;                          /* the master reads the rest, then sees the end */
    }
    bool orphan = mine && !task_alive(p->owner, p->owner_serial);
    arch_irq_restore(f);
    if (!mine) return;
    wake(&p->out_data);
    poll_notify(p);                             /* readable: a read gives what is left, then 0 */
    if (orphan) release(p, gen);
}

/* The session of a pty: a command line, or an interactive shell in home ("" or NULL) or, with in_dir, in the
 * folder that text names. */
static int spawn(int h, const char *line, bool in_dir)
{
    struct pty *p = by_handle(h);
    if (!p || (line && strlen(line) >= CMDLINE_MAX)) return -1;
    /* Ended tasks are collected first: with a full task table task_create() cannot do that itself while
     * interrupts are masked, and would fail although slots are only waiting to be freed. */
    task_make_room();
    /* One piece: is it still this pty, and without a session? Then its command line, the task and the note
     * of the task. Taken apart, two callers could both start a session on one pty, and a caller overtaken
     * by a close and a new open of the slot would write its line into the new pty and start a session
     * there. (The session must also not run before it is recorded.) The line is in kernel memory: copying
     * it cannot fault. */
    irq_state_t f = arch_irq_save();
    int pid = -1;
    bool mine = by_handle(h) == p && !p->sh_pid;
    if (mine && line && *line && !p->line) p->line = kmalloc_owner(CMDLINE_MAX, OWNER_KERNEL);
    if (mine && (p->line || !line || !*line)) {
        if (p->line) strlcpy(p->line, line ? line : "", CMDLINE_MAX);
        p->in_dir = in_dir;
        pid = task_create("sh", session_task, p, SHELL_STACK, 2, &p->slave);
        if (pid >= 0) { p->sh_pid = pid; p->sh_serial = tasks[pid].serial; }
        /* no task: an ordinary error. The pty is as it was and can be asked again; its line is wiped */
        else wipe_line(p);
    }
    arch_irq_restore(f);
    return pid;
}

void pty_developer(int h, bool allow)
{
    struct pty *p = by_handle(h);
    if (p && !p->sh_pid) p->developer = allow;
}

int pty_spawn(int h, const char *line) { return spawn(h, line, false); }

int pty_spawn_in(int h, const char *dir)
{
    /* vfs_chdir() would take a relative path from the home folder, and cannot take a longer one */
    if (dir && (dir[0] != '/' || strlen(dir) >= VPATH_MAX)) dir = NULL;
    return spawn(h, dir, true);
}

/* ---- slave end: the session's struct tty ---- */
static int slave_avail(struct tty *t)
{
    struct pty *p = t->priv;
    if (!owner_alive(p)) return 1;              /* make the reader call getc and learn that the terminal is gone */
    return (int)(p->ih - p->it);
}

static int slave_getc(struct tty *t)
{
    struct pty *p = t->priv;
    for (;;) {
        irq_state_t f = arch_irq_save();
        if (p->state == PTY_OPEN && p->ih != p->it) {
            int c = p->in[p->it++ % PTY_IN_SIZE];
            bool was_full = p->ih - p->it == PTY_IN_SIZE - 1;
            arch_irq_restore(f);
            if (was_full) poll_notify(p);       /* room for keys again */
            return c;
        }
        arch_irq_restore(f);
        if (!owner_alive(p)) return -1;
        sem_wait_timeout(&p->in_data, 250);     /* the timeout notices an owner that ended without closing */
    }
}

static void slave_unread(struct tty *t, const char *s, int n)
{
    struct pty *p = t->priv;
    irq_state_t f = arch_irq_save();
    int room = p->state == PTY_OPEN ? (int)(PTY_IN_SIZE - (p->ih - p->it)) : 0;
    if (n > room) n = room;
    p->it -= (uint32_t)n;
    for (int i = 0; i < n; i++) p->in[(p->it + (uint32_t)i) % PTY_IN_SIZE] = (uint8_t)s[i];
    arch_irq_restore(f);
    if (n) wake(&p->in_data);
}

/* Output of the session. "\n" becomes "\r\n" (the job of a terminal's line discipline), so the
 * terminal program can treat LF as a plain line feed. Blocks while the ring is full. */
static void slave_write(struct tty *t, const char *s, int n)
{
    struct pty *p = t->priv;
    int i = 0;
    bool cr = false;                            /* the CR of the current "\n" is already in the ring */
    while (i < n) {
        irq_state_t f = arch_irq_save();
        if (p->state != PTY_OPEN) { arch_irq_restore(f); return; }
        bool was_empty = p->oh == p->ot;
        while (i < n && p->oh - p->ot < PTY_OUT_SIZE) {
            if (s[i] == '\n' && !cr) { p->out[p->oh++ % PTY_OUT_SIZE] = '\r'; cr = true; continue; }
            p->out[p->oh++ % PTY_OUT_SIZE] = (uint8_t)s[i++];
            cr = false;
        }
        bool wrote = p->oh != p->ot;
        arch_irq_restore(f);
        if (was_empty && wrote) {
            wake(&p->out_data);
            poll_notify(p);
        }
        if (i < n) {
            if (!owner_alive(p)) return;        /* nobody will ever read it */
            sem_wait_timeout(&p->out_space, 250);
        }
    }
}
