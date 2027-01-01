/* Apps: programs from apps/ that run as tasks of their own (see c3os.h).
 *
 * In the foreground the shell starts the app as a new task and waits for it. While it waits it is
 * the only reader of the terminal: it hands the keys to the app and ends the app on Ctrl-C. The app
 * therefore never blocks the shell's terminal for good, and a crash or a kill only costs the app.
 *
 * With "< file" the app's input is the file, read byte for byte from the shell's redirection; the keys are
 * then only watched for Ctrl-C. */
#include "c3os.h"
#include "hal.h"
#include "shell.h"
#include "poll.h"
#include "pgrp.h"

#define APP_STACK_DEFAULT 8192
#define IN_SIZE 64

struct app_proc {
    struct tty tty;                 /* the app's terminal */
    struct tty *out;                /* where its output goes */
    const struct cmd *cmd;
    int argc;
    char **argv;                    /* a copy of the arguments, in the same block after this struct */
    char **envp;                    /* and of current_task->envp, NULL if the shell exported nothing */
    sem_t done, in_sem;
    volatile uint8_t in_head, in_tail;
    char in[IN_SIZE];
    volatile bool raw, detached, eof;
    struct app_termios termios;
    bool redirected;                /* input comes from a redirection (out->read), not from the keys */
    volatile uint8_t leader, fg;    /* the group the program leads, and the foreground group (0: that one) */
    int code;
};

static struct app_proc *proc_of(struct tty *t) { return t->priv; }
static int app_tty_getc(struct tty *t);

struct app_termios *app_termios(struct tty *t) { return t && t->getc == app_tty_getc ? &proc_of(t)->termios : NULL; }

/* A block of redirected input, 0 at its end. A detached app has none: the shell closes the file. */
static int app_tty_read(struct tty *t, void *buf, int n)
{
    struct app_proc *p = proc_of(t);
    struct tty *from = p->out;      /* once: detaching switches it to the console, which has no read */
    int got = p->detached || !from->read ? 0 : from->read(from, buf, n);
    if (got <= 0) p->eof = true;
    return got;
}

static int app_tty_avail(struct tty *t)
{
    struct app_proc *p = proc_of(t);
    if (p->redirected) return 1;    /* a file never leaves a reader waiting; at its end one read tells so */
    return (uint8_t)(p->in_head - p->in_tail);
}

static int app_tty_getc(struct tty *t)
{
    struct app_proc *p = proc_of(t);
    if (p->redirected) {
        uint8_t c;
        return app_tty_read(t, &c, 1) == 1 ? c : -1;
    }
    for (;;) {
        if (p->in_head != p->in_tail) { smp_mb(); return (uint8_t)p->in[p->in_tail++ % IN_SIZE]; }
        if (p->detached || p->eof) return -1;
        sem_wait_timeout(&p->in_sem, 500);
    }
}

bool app_console_open(struct tty *t)
{
    if (!app_tty_under(t)) return false;
    struct app_proc *p = proc_of(t);
    struct tty *term = p->out->term ? p->out->term : p->out;
    /* the keys are handed on by app_run() only while it watches a terminal (not the data behind the shell) */
    return !p->detached && !term->pipe && !sh_output_is_file(p->out);
}

/* The keys as typed, also while the program's input is a redirection */
int app_console_read(struct tty *t, void *buf, int n)
{
    struct app_proc *p = proc_of(t);
    int got = 0;
    while (p->in_head == p->in_tail) {
        if (p->detached) return 0;
        sem_wait_timeout(&p->in_sem, 500);
    }
    smp_mb();
    while (got < n && p->in_head != p->in_tail) ((char *)buf)[got++] = p->in[p->in_tail++ % IN_SIZE];
    return got;
}

static void app_tty_write(struct tty *t, const char *s, int n)
{
    struct app_proc *p = proc_of(t);
    p->out->write(p->out, s, n);
}

int app_tty_foreground(const struct tty *t)
{
    if (!t || t->getc != app_tty_getc) return -1;
    const struct app_proc *p = t->priv;
    return p->detached ? -1 : p->fg ? p->fg : p->leader;
}

int app_tty_program(const struct tty *t) { return ((const struct app_proc *)t->priv)->leader; }

void app_tty_set_foreground(struct tty *t, int g)
{
    if (t && t->getc == app_tty_getc) proc_of(t)->fg = (uint8_t)g;
}

struct tty *app_tty_under(struct tty *t) { return t && t->getc == app_tty_getc ? proc_of(t)->out : NULL; }

static void app_entry(void *arg)
{
    struct app_proc *p = arg;
    current_task->envp = p->envp;
    p->code = p->cmd->main(p->argc, p->argv);
    if (!p->detached) sem_post(&p->done);
}

int app_run(const struct cmd *c, struct tty *t, int argc, char **argv)
{
    /* The shell's line buffer is reused while the app runs, so the app gets a copy of its arguments: all of
     * them, in the block of the struct. The shell limits a command line (128 words, 4096 characters), a
     * program checks what it accepts itself (proc/exec.c); nothing is cut here. */
    size_t bytes = 0;
    for (int i = 0; i < argc; i++) bytes += strlen(argv[i]) + 1;
    size_t vec = ((size_t)argc + 1) * sizeof(char *);
    /* and of the environment, which the shell frees when we return, while a detached app lives on */
    char *const *env = current_task->envp;
    int envc = 0;
    for (; env && env[envc]; envc++) bytes += strlen(env[envc]) + 1;
    if (env) vec += ((size_t)envc + 1) * sizeof(char *);
    struct app_proc *p = kmalloc(sizeof(*p) + vec + bytes);    /* owned by this shell task until the app detaches */
    if (!p) { tputs(t, "-sh: out of memory\n"); return -1; }
    memset(p, 0, sizeof(*p));
    p->argv = (char **)(p + 1);
    char *text = (char *)(p + 1) + vec;
    for (int i = 0; i < argc; i++) {
        size_t n = strlen(argv[i]) + 1;
        memcpy(text, argv[i], n);
        p->argv[p->argc++] = text;
        text += n;
    }
    p->argv[argc] = NULL;
    if (env) {
        p->envp = p->argv + argc + 1;
        for (int i = 0; i < envc; i++) {
            size_t n = strlen(env[i]) + 1;
            memcpy(text, env[i], n);
            p->envp[i] = text;
            text += n;
        }
        p->envp[envc] = NULL;
    }
    p->cmd = c;
    p->out = t;
    p->tty.getc = app_tty_getc;
    p->tty.avail = app_tty_avail;
    p->tty.write = app_tty_write;
    p->tty.priv = p;
    p->tty.term = &p->tty;
    p->tty.err = t->err;                        /* "2> file", or past "> file" to the terminal */
    if (t->term == t && t->pipe == 2) p->eof = true;    /* first stage of a pipeline: no input */
    /* Piped input that can be read in blocks ("< file", a pipeline stage): read it, do not type it in */
    if (t->pipe == 1 && t->read) {
        p->redirected = true;
        p->tty.pipe = 1;
        p->tty.read = app_tty_read;
    }
    sem_init(&p->done, 0);
    sem_init(&p->in_sem, 0);

    struct tty *in = t->term ? t->term : t;
    task_make_room();                               /* now: no collecting with interrupts masked */
    irq_state_t f = arch_irq_save();                /* the app must not run before it is linked to us */
    int pid = task_create(c->name, app_entry, p, c->stack ? c->stack : APP_STACK_DEFAULT, 2, &p->tty);
    uint32_t serial = 0;
    if (pid >= 0) {
        tasks[pid].parent = (uint8_t)current_task->id;      /* dies with this shell (closed SSH session, ...) */
        tasks[pid].dev_uid = current_task->dev_uid;         /* a command of the shell's: its developer mark */
        serial = tasks[pid].serial;
        tasks[pid].pgrp = p->leader = (uint8_t)pid;    /* what it starts is of its group until it says otherwise */
    }
    arch_irq_restore(f);
    if (pid < 0) { tputs(t, "-sh: cannot create task\n"); kfree(p); return -1; }

    int code = 0;
    bool in_eof = false, interrupted = false;
    for (;;) {
        if (sem_wait_timeout(&p->done, 20)) {
            if (p->detached) {
                heap_set_owner(p, pid);             /* now the app's: released when it ends */
                tprintf(t, "[%d] %s runs in the background\n", pid, c->name);
                return 0;
            }
            code = p->code;
            break;
        }
        if (!task_alive(pid, serial)) {
            /* Killed or crashed, unless it finished in the instant after the wait above gave up: then its
             * status is there to take (without this, a command that worked now and then returned -1). */
            code = sem_wait_timeout(&p->done, 1) && !p->detached ? p->code : interrupted ? 130 : -1;
            break;
        }
        bool stop = in->gone && *in->gone;          /* a pipeline stage whose reader has gone: like SIGPIPE */
        /* With redirected input, piped data behind the shell (a script from a pipe) is left where it is */
        while (!stop && !in_eof && !(p->redirected && in->pipe) && in->avail && in->avail(in) > 0) {
            int ch = tty_getc(in);
            if (ch < 0 && in->pipe == 1) { in_eof = true; p->eof = true; sem_post(&p->in_sem); poll_notify(&p->tty); } /* end of piped input */
            else if (ch < 0) stop = true;
            else if (ch == 0x03 && (!p->raw || p->redirected)) {
                tputs(in, "^C\n");
                /* Another group in the foreground gets SIGINT, and the program goes on. With nobody left in that
                 * group the program's own gets the signal: it may have forgotten to take the terminal back, and
                 * nothing else would stop it. It is not ended outright, as it may also be a shell that is about to
                 * take it back when Ctrl-C comes a second time: a shell ignores or handles SIGINT. */
                int fg = p->fg;
                if (!fg || fg == p->leader) stop = true;
                else if (!signal_foreground(&tasks[pid], fg, 2 /* SIGINT */)) {
                    signal_foreground(&tasks[pid], p->leader, 2);
                    interrupted = true;
                }
            }
            else if ((uint8_t)(p->in_head - p->in_tail) < IN_SIZE) {
                p->in[p->in_head % IN_SIZE] = (char)ch;
                smp_mb();
                p->in_head++;
                sem_post(&p->in_sem);
                poll_notify(&p->tty);
            }
        }
        if (stop) { task_kill_serial(pid, serial); code = 130; break; }     /* 130: interrupted, scripts stop too */
    }
    /* the app (and its threads) can no longer run, so nothing uses p any more */
    while (task_alive(pid, serial)) task_sleep(1);
    /* Keys handed on while it ran and never read were typed ahead for the shell ("cmd; next" sent at once) */
    if (!p->redirected && in->unread && p->in_head != p->in_tail) {
        char left[IN_SIZE];
        int n = 0;
        while (p->in_tail != p->in_head) left[n++] = p->in[p->in_tail++ % IN_SIZE];
        in->unread(in, left, n);
    }
    kfree(p);
    return code;
}

/* Background ("app &", services): the calling task is already a task of its own, so the app's
 * main runs right in it. It has no terminal input. */
int app_call(const struct cmd *c, struct tty *t, int argc, char **argv)
{
    struct tty *saved = current_task->tty;
    current_task->tty = t;
    int code = c->main(argc, argv);
    current_task->tty = saved;
    return code;
}

/* ---- the calls behind c3os.h ---- */
static struct app_proc *my_proc(void)
{
    struct tty *t = current_task->tty;
    return t && t->getc == app_tty_getc ? proc_of(t) : NULL;
}

bool app_in_background(void)
{
    struct app_proc *p = my_proc();
    return (current_task->flags & TF_BG) || !current_task->tty || (p && p->detached);
}

void app_background(void)
{
    struct app_proc *p = my_proc();
    if (!p || p->detached) return;
    irq_state_t f = arch_irq_save();
    struct task *main_task = current_task->app ? &tasks[current_task->app] : current_task;
    main_task->parent = 0;                  /* no longer ends with the shell */
    p->out = &console_tty;
    p->tty.err = NULL;                          /* it was the shell's */
    p->detached = true;
    poll_notify(&p->tty);                   /* no more input for it: its terminal reads as ended */
    arch_irq_restore(f);
    sem_post(&p->done);
    task_yield();
}

void app_raw(bool on)
{
    struct app_proc *p = my_proc();
    if (p) p->raw = on;
}

static void out_put(void *ctx, char c)
{
    struct { char buf[64]; int n; struct tty *t; } *o = ctx;
    o->buf[o->n++] = c;
    if (o->n == (int)sizeof(o->buf)) { o->t->write(o->t, o->buf, o->n); o->n = 0; }
}

int printf(const char *fmt, ...)
{
    struct { char buf[64]; int n; struct tty *t; } o;
    o.n = 0;
    o.t = current_task->tty;
    va_list ap;
    va_start(ap, fmt);
    if (!o.t) { kvprintf(fmt, ap); va_end(ap); return 0; }     /* kernel tasks: to the system log */
    kvfmt(out_put, &o, fmt, ap);
    va_end(ap);
    if (o.n) o.t->write(o.t, o.buf, o.n);
    return 0;
}

int puts(const char *s)
{
    struct tty *t = current_task->tty;
    if (t) { tputs(t, s); tputs(t, "\n"); }
    else kprintf("%s\n", s);
    return 0;
}

int putchar(int c)
{
    struct tty *t = current_task->tty;
    char ch = (char)c;
    if (t) t->write(t, &ch, 1);
    else kprintf("%c", c);
    return c;
}

int getchar(void)
{
    struct tty *t = current_task->tty;
    if (!t || (!t->pipe && app_in_background())) return -1;     /* a pipe is read in the background too */
    return tty_getc(t);
}

/* Has the input ended (a pipe that ran dry, no terminal, running in the background) with nothing left to read?
 * For a program that must not wait in getchar(): key_pressed() alone cannot tell "nothing yet" from "never".
 * A program in a pipeline runs on the stage's own tty, which knows; an app behind a keyboard buffer of its own
 * (app_run) knows from that buffer. */
bool app_input_ended(void)
{
    struct tty *t = current_task->tty;
    if (!t) return true;
    if (t->input_ended) return t->input_ended(t);
    if (app_in_background()) return true;
    struct app_proc *p = my_proc();
    return p && p->eof && p->in_head == p->in_tail;
}

bool key_pressed(void)
{
    struct tty *t = current_task->tty;
    return t && (t->pipe || !app_in_background()) && t->avail && t->avail(t) > 0;
}

int readline(const char *prompt, char *buf, int max)
{
    struct tty *t = current_task->tty;
    if (max > 0) buf[0] = 0;
    if (!t || app_in_background()) return -1;
    if (prompt) tputs(t, prompt);
    return shell_read_line(t, buf, max, true);
}

uint32_t millis(void) { return (uint32_t)(platform_time_us() / 1000); }

static int start_thread(const char *name, void (*fn)(void *), void *arg, uint32_t stack, int prio)
{
    irq_state_t f = arch_irq_save();
    int id = task_create(name, fn, arg, stack, prio, current_task->tty);
    if (id >= 0) {
        int owner = current_task->app ? current_task->app : current_task->id;
        tasks[id].parent = (uint8_t)owner;      /* ends with the app */
        tasks[id].app = (uint8_t)owner;         /* and allocates in its name */
        tasks[id].flags = current_task->flags;
    }
    arch_irq_restore(f);
    return id;
}

int thread_start_ex(const char *name, void (*fn)(void *), void *arg, uint32_t stack_bytes, int prio)
{
    if (prio < 1) prio = 1;
    if (prio > PRIO_MAX) prio = PRIO_MAX;
    return start_thread(name, fn, arg, stack_bytes < 1024 ? 1024 : stack_bytes, prio);
}

int thread_start(void (*fn)(void *), void *arg)
{
    return start_thread(current_task->name, fn, arg, 4096, current_task->prio);
}

bool thread_running(int id)
{
    return id > 0 && id < MAX_TASKS && tasks[id].state != T_FREE && tasks[id].state != T_ZOMBIE && tasks[id].state != T_ENDED;
}

static int file_put(const char *path, const void *data, int len, int flags)
{
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | flags);
    if (fd < 0) return fd;
    int n = vfs_write(fd, data, (uint32_t)len);
    vfs_close(fd);
    return n;
}

int file_write(const char *path, const void *data, int len)  { return file_put(path, data, len, VO_TRUNC); }
int file_append(const char *path, const void *data, int len) { return file_put(path, data, len, VO_APPEND); }

int file_read(const char *path, void *buf, int max)
{
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return fd;
    int total = 0, n;
    while (total < max && (n = vfs_read(fd, (char *)buf + total, (uint32_t)(max - total))) > 0) total += n;
    vfs_close(fd);
    return total;
}
