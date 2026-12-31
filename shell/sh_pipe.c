/* Pipelines: "a | b | c". Every stage is a task of its own and the stages are connected by small
 * bounded pipes, so memory stays constant however much data flows. A stage sees its pipes through a
 * struct tty: the output of the left stage goes into the pipe, the input of the right stage comes out
 * of it and ends (getc() == -1) when the left stage has finished. With "< file" the first stage reads the
 * file through the shell's redirection.
 *
 * Output that is lost ends the stage that wrote it: the last stage sees the "gone" flag of its redirection,
 * and a stage that ends closes its input, which stops the writers in front of it. */
#include "sh.h"
#include "pipe.h"
#include "hal.h"

#define SHELL_PIPE_SIZE PIPE_PAGE       /* bytes; small ones cost a task switch and a file write each time */

struct stage {
    struct tty tty;
    struct tty *src;                    /* first stage: where "< file" comes from, or NULL */
    struct pipe *in, *out;
    bool in_closed, out_closed;         /* this stage has given up that end (by itself, or the shell for it) */
    bool lost;                          /* output to a file of its own was lost (sh_stage_write_failed) */
    bool pageable;                      /* last stage, output on the terminal, and the shell reads it */
    volatile bool keys;                 /* the stage asked for the keys (sh_console_open) */
    volatile uint8_t key_head, key_tail;
    char key[32];                       /* keys on their way to the stage */
    sem_t key_sem;
    struct tty *final;                  /* where the last stage writes */
    struct interp *ip;
    int argc;
    char **argv;
    int status;
    int pid;
    uint32_t serial;
    volatile bool done;
    sem_t *donesem;
};

/* One byte, blocking; -1 at the end of the data */
static int stage_getc(struct tty *t)
{
    struct stage *s = t->priv;
    uint8_t c;
    if (s->src) return shell_stdin_read(s->src, &c, 1) == 1 ? c : -1;
    return s->in && pipe_read(s->in, &c, 1, false) == 1 ? c : -1;
}

/* A block of bytes, blocking until there is at least one; 0 at the end of the data */
static int stage_read(struct tty *t, void *buf, int n)
{
    struct stage *s = t->priv;
    if (s->src) return shell_stdin_read(s->src, buf, n);
    long got = s->in ? pipe_read(s->in, buf, (size_t)n, false) : 0;
    return got > 0 ? (int)got : 0;
}

static int stage_avail(struct tty *t)
{
    struct stage *s = t->priv;
    if (s->src) return 1;               /* a file never leaves a reader waiting */
    return s->in ? pipe_avail(s->in) : 0;
}

/* The writer is looked at before the count, as in pipe_get(): no byte can slip in between */
static bool stage_input_ended(struct tty *t)
{
    struct stage *s = t->priv;
    if (s->src) return false;
    if (!s->in) return true;
    bool closed = !s->in->writers;
    return closed && s->in->head == s->in->tail;
}

static void stage_write(struct tty *t, const char *str, int n)
{
    struct stage *s = t->priv;
    if (s->out) pipe_write(s->out, str, (size_t)n, false);      /* a broken pipe drops the data */
    else s->final->write(s->final, str, n);
}

void sh_stage_write_failed(struct tty *t)
{
    if (t->write == stage_write) ((struct stage *)t->priv)->lost = true;
}

bool sh_console_open(struct tty *t)
{
    if (t->write != stage_write) return false;
    struct stage *s = t->priv;
    if (!s->pageable) return false;
    s->keys = true;
    return true;
}

int sh_console_read(struct tty *t, void *buf, int n)
{
    if (t->write != stage_write) return 0;
    struct stage *s = t->priv;
    int got = 0;
    while (s->key_head == s->key_tail) sem_wait_timeout(&s->key_sem, 500);
    smp_mb();
    while (got < n && s->key_head != s->key_tail) ((char *)buf)[got++] = s->key[s->key_tail++ % sizeof(s->key)];
    return got;
}

struct tty *sh_console(struct tty *t)
{
    return t->write == stage_write ? ((struct stage *)t->priv)->final : t;
}

/* Give up the stage's ends, once. The pipes are freed at the end of the pipeline, when no stage is left. */
static void stage_close(struct stage *s)
{
    irq_state_t f = arch_irq_save();
    bool out = s->out && !s->out_closed, in = s->in && !s->in_closed;
    s->out_closed = s->in_closed = true;
    arch_irq_restore(f);
    if (out) pipe_close(s->out, true);
    if (in) pipe_close(s->in, false);
}

static void stage_main(void *arg)
{
    struct stage *s = arg;
    s->status = sh_exec_argv(s->ip, &s->tty, s->argc, s->argv, true);
    stage_close(s);
    s->done = true;
    sem_post(s->donesem);
}

/* Run n stages; with limit_ms, end them all when it has passed (status 124) */
static int run_stages(struct interp *ip, struct tty *out, struct tty *in, int n, const struct stage_def *defs,
                      char **argv, uint32_t limit_ms)
{
    int status = 1;
    struct pipe *pipes[MAX_STAGES];
    struct stage *st[MAX_STAGES];
    sem_t *donesem = kmalloc(sizeof(*donesem));
    int made = 0;
    memset(pipes, 0, sizeof(pipes));
    memset(st, 0, sizeof(st));
    if (!donesem) { sh_message(out, "-sh: out of memory"); return 1; }
    sem_init(donesem, 0);
    for (int i = 0; i < n; i++) {
        st[i] = kcalloc(1, sizeof(struct stage));
        if (i < n - 1) pipes[i] = pipe_new(SHELL_PIPE_SIZE);
        if (!st[i] || (i < n - 1 && !pipes[i])) { sh_message(out, "-sh: out of memory"); goto cleanup; }
    }
    for (int i = 0; i < n; i++) {
        struct stage *s = st[i];
        s->in = i ? pipes[i - 1] : NULL;
        s->out = i < n - 1 ? pipes[i] : NULL;
        s->final = out;
        s->src = i ? NULL : in;
        s->ip = ip;
        s->argc = defs[i].argc;
        s->argv = argv + defs[i].first;
        s->donesem = donesem;
        sem_init(&s->key_sem, 0);
        s->pageable = i == n - 1 && ip->ss->interactive && !(current_task->flags & TF_BG) && !sh_output_is_file(out);
        s->tty.getc = stage_getc;
        s->tty.read = s->in || s->src ? stage_read : NULL;
        s->tty.avail = stage_avail;
        s->tty.input_key = s->in;
        s->tty.write = stage_write;
        s->tty.input_ended = stage_input_ended;
        s->tty.priv = s;
        s->tty.err = ip->err_to_out ? NULL : tty_err(out);      /* errors stay out of the pipes, unless "2>&1" */
        s->tty.term = &s->tty;
        s->tty.pipe = s->in || s->src ? 1 : 2;
        s->tty.gone = s->out ? &s->out->broken : out->gone;     /* last stage: "> file" full, or an outer pipe */
    }
    for (int i = 0; i < n; i++) {
        struct stage *s = st[i];
        uint32_t stack = sh_stage_stack(s->argv[0]);    /* looks the command up: before interrupts go off */
        task_make_room();                               /* now: no collecting with interrupts masked */
        irq_state_t f = arch_irq_save();                /* the stage must not run before it is linked to us */
        s->pid = task_create(s->argv[0], stage_main, s, stack, 2, &s->tty);
        if (s->pid >= 0) {
            tasks[s->pid].parent = (uint8_t)current_task->id;        /* dies with this shell */
            tasks[s->pid].flags = current_task->flags & TF_BG;
            tasks[s->pid].dev_uid = current_task->dev_uid;          /* the developer mark: a stage is the shell */
            s->serial = tasks[s->pid].serial;
        }
        arch_irq_restore(f);
        if (s->pid < 0) { sh_message(out, "-sh: cannot create task"); goto cleanup; }
        made++;
    }

    {
        struct session *ss = ip->ss;
        bool interactive = ss->interactive && !(current_task->flags & TF_BG);
        struct tty *term = out->term ? out->term : out;
        bool intr = false, late = false;
        uint64_t end = limit_ms ? platform_time_us() + (uint64_t)limit_ms * 1000 : 0;
        for (;;) {
            int done = 0;
            for (int i = 0; i < n; i++) {
                /* The task is asked about first: a stage sets done before its task ends, so done that is still
                 * unset after the task has gone means killed or crashed. The other order overwrites the status
                 * of a stage that finishes on another core between the two looks. */
                bool alive = st[i]->done || task_alive(st[i]->pid, st[i]->serial);
                if (!alive && !st[i]->done) {
                    st[i]->status = 1;
                    stage_close(st[i]);
                    st[i]->done = true;
                }
                if (st[i]->done) done++;
            }
            if (done == n) break;
            if (end && platform_time_us() >= end) { late = true; break; }
            sem_wait_timeout(donesem, 20);
            /* keys only: the input of a stage is data for its command, not to be read here ("... | timeout 5 cat") */
            while (interactive && !term->pipe && term->avail && term->avail(term) > 0) {
                int c = tty_getc(term);
                if (c == 0x03 || c < 0) { intr = true; break; }
                struct stage *last = st[n - 1];
                if (last->keys && (uint8_t)(last->key_head - last->key_tail) < sizeof(last->key)) {
                    last->key[last->key_head % sizeof(last->key)] = (char)c;
                    smp_mb();
                    last->key_head++;
                    sem_post(&last->key_sem);
                }
            }
            if (intr) break;
        }
        if (intr || late) {
            if (intr) tputs(term, "^C\n");
            for (int i = 0; i < n; i++) task_kill_serial(st[i]->pid, st[i]->serial);
            for (int i = 0; i < n; i++) stage_close(st[i]);
            status = intr ? 130 : 124;
        } else {
            status = st[n - 1]->status;
            for (int i = 0; i < n; i++)
                if (st[i]->lost && !status) status = 1;
        }
    }

cleanup:
    for (int i = 0; i < made; i++) {                    /* the stages can no longer touch our memory once they are gone */
        if (status == 1 && st[i]->done == false) { task_kill_serial(st[i]->pid, st[i]->serial); stage_close(st[i]); }
        while (task_alive(st[i]->pid, st[i]->serial)) task_sleep(1);
    }
    for (int i = 0; i < n; i++) { kfree(st[i]); pipe_free(pipes[i]); }
    kfree(donesem);
    return status;
}

int sh_run_pipeline(struct interp *ip, struct tty *out, struct tty *in)
{
    return run_stages(ip, out, in, ip->nstage, ip->stage, ip->argv, 0);
}

int sh_run_timed(struct interp *ip, struct tty *out, struct tty *in, int argc, char **argv, uint32_t limit_ms)
{
    struct stage_def one = { 0, argc };
    return run_stages(ip, out, in, 1, &one, argv, limit_ms);
}
