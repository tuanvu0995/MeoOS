/* The GPU core's job queue (proc/gpu_queue.c, proc/gpu_sched.c): the order of the jobs, and that every fence is
 * published and signalled once whatever happens. One thread: see stubs/gpuq/ksync.h. */
#include <stdio.h>
#include <string.h>
#include "gpu_core.h"
#include "gpu_sched.h"
#include "test.h"

static uint64_t now = 1000;
static int locked, nokill, tasks;
static bool lost, composer_right = true, no_task;

void sem_init(sem_t *s, int count) { s->count = count; }
void sem_post(sem_t *s) { s->count++; }
void sem_wait(sem_t *s) { CHECK(s->count); s->count--; }     /* the queue's task, which never runs here */
static bool task_dead;                      /* the queue's task faulted in the driver */
bool sem_wait_timeout(sem_t *s, uint32_t ms)    /* only a submitter that waits for its start gets here */
{
    if (!s->count && task_dead) lost = true;
    else while (!s->count) CHECK(gpu_queue_step());
    return sem_take(s, ms);
}
bool sem_take(sem_t *s, uint32_t ms) { if (!s->count) return false; s->count--; return true; }
void rmutex_lock(struct rmutex *m) { CHECK(!m->depth); m->depth++; locked++; }
void rmutex_unlock(struct rmutex *m) { CHECK(m->depth); m->depth--; locked--; }
int task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack, int priority, void *out)
{
    if (no_task) return -1;
    tasks++;
    return 0;
}
void task_sleep(uint32_t ms) { now += ms * 1000ull; CHECK(gpu_queue_step()); }     /* drain: the task runs */
void task_nokill_enter(void) { nokill++; }
void task_nokill_leave(void) { nokill--; }
uint64_t platform_time_us(void) { return now; }
bool gpu_driver_is_lost(void) { return lost; }
bool gpu_file_composer(const struct gpu_file *f) { CHECK(!locked); return composer_right; }

#define FENCES 128
static struct gpu_fence fence[FENCES];
/* what the test knows of each beyond the core's own: its dependencies and what was done with it */
static struct seen { bool deps, submitted; int published, signals; } seen[FENCES];
#define SEEN(x) (&seen[(x) - fence])
static int used;
static struct gpu_fence *new_fence(void)
{
    struct gpu_fence *x = &fence[used++ % FENCES];
    *x = (struct gpu_fence){ .refs = 1 };
    *SEEN(x) = (struct seen){ .deps = true };
    return x;
}
bool gpu_fence_deps_done(const struct gpu_fence *x) { return SEEN(x)->deps; }
void gpu_fence_ref(struct gpu_fence *x) { x->refs++; }
void gpu_fence_unref(struct gpu_fence *x) { CHECK(x->refs > 0); x->refs--; }
void gpu_fence_publish(struct gpu_fence *x, bool submitted) { CHECK(x->refs > 0); SEEN(x)->published++; SEEN(x)->submitted = submitted; }
void gpu_fence_signal(struct gpu_fence *x, bool ok) { SEEN(x)->signals++; x->ok = ok; x->refs--; gpu_queue_wake(); }

static char ran[256];
static int start_error;
static bool hangs;
static struct gpu_fence *running;
static uint64_t run_us = 100;
static int dones;
static int j_start(void *ctx, const void *data, struct gpu_fence *f)
{
    CHECK(!locked);
    if (start_error) return start_error;
    strncat(ran, data, 1);
    running = f;
    return 0;
}
static bool j_finish(void *ctx)
{
    CHECK(!locked);
    now += run_us;
    gpu_fence_signal(running, !hangs);
    return !hangs;
}
static void j_done(void *ctx, const void *data, bool composer, uint64_t queued, uint64_t start, uint64_t run)
{
    dones++;
}
static const struct gpu_job_ops ops = { j_start, j_finish, j_done };

static struct gpu_file file[3];

/* A job named by one letter, of program 'owner' through file[f] */
static struct gpu_fence *push(char name, int f, uint32_t owner, bool composer)
{
    struct gpu_fence *x = new_fence();
    struct gpu_job job = { .ops = &ops, .file = &file[f], .owner = owner, .composer = composer,
                           .data = &name, .size = 1 };
    CHECK(gpu_queue_push(x, &job, false) == 0);
    return x;
}

static void run_all(void) { while (gpu_queue_step()) { } }
static void again(void) { memset(ran, 0, sizeof(ran)); }

static void once(const struct gpu_fence *x, bool ok)
{
    CHECK(SEEN(x)->signals == 1 && SEEN(x)->published == 1 && x->ok == ok && x->refs == 0);
}

int main(void)
{
    SECTION("queued and published at once, run later, in the order of one file");
    struct gpu_fence *a = push('a', 0, 1, false), *b = push('b', 0, 1, false);
    CHECK(SEEN(a)->published == 1 && SEEN(a)->submitted && !SEEN(a)->signals && !ran[0] && tasks == 1);
    CHECK(gpu_queue_busy(&file[0]) && !gpu_queue_busy(&file[1]));
    run_all();
    CHECK(!strcmp(ran, "ab") && dones == 2 && !gpu_queue_busy(&file[0]));
    once(a, true), once(b, true);

    SECTION("the program that had less GPU time goes first");
    again();
    push('a', 0, 1, false), push('b', 0, 1, false), push('c', 1, 2, false), push('d', 1, 2, false);
    run_all();
    CHECK(!strcmp(ran, "cadb"));                    /* it first, then in turns: no credit for being away */

    SECTION("the composer first, and one of the others after four of its jobs");
    again();
    push('p', 1, 2, false);
    for (int i = 0; i < 6; i++) push('c', 0, 9, true);
    run_all();
    CHECK(!strcmp(ran, "ccccpcc"));

    SECTION("a job that waits holds up its own file only");
    again();
    a = push('a', 0, 1, false), SEEN(a)->deps = false;
    push('b', 0, 1, false), push('c', 1, 2, false);
    run_all();
    CHECK(!strcmp(ran, "c") && gpu_queue_busy(&file[0]));
    SEEN(a)->deps = true;
    run_all();
    CHECK(!strcmp(ran, "cab"));

    SECTION("a dependency that never signals: failed after 10 s, the jobs behind it go on");
    again();
    a = push('a', 0, 1, false), SEEN(a)->deps = false;
    b = push('b', 0, 1, false);
    now += 9999999;
    run_all();
    CHECK(!ran[0]);
    now += 2;
    run_all();
    CHECK(!strcmp(ran, "b"));
    once(a, false), once(b, true);

    SECTION("a submitter that waits for the start hears its error, and nothing is published as submitted");
    again();
    struct gpu_fence *x = new_fence();
    struct gpu_job job = { .ops = &ops, .file = &file[0], .owner = 1, .data = "w", .size = 1 };
    CHECK(gpu_queue_push(x, &job, true) == 0 && !strcmp(ran, "w") && SEEN(x)->submitted);
    run_all();
    once(x, true);
    start_error = -C3_ENOMEM;
    x = new_fence();
    CHECK(gpu_queue_push(x, &job, true) == -C3_ENOMEM && !SEEN(x)->submitted);
    run_all();
    once(x, false);
    a = push('a', 0, 1, false);                     /* not waited for: the fence tells */
    run_all();
    once(a, false);
    CHECK(SEEN(a)->submitted);
    start_error = 0;

    SECTION("three hangs in a minute: the program is refused, queued jobs too, and no other");
    again();
    hangs = true;
    push('a', 0, 5, false), push('b', 0, 5, false), push('c', 0, 5, false);
    b = push('d', 0, 5, false);
    run_all();
    CHECK(!strcmp(ran, "abc"));
    once(b, false);
    hangs = false;
    x = new_fence();
    job.owner = 5;
    CHECK(gpu_queue_push(x, &job, false) == -C3_EIO);
    once(x, false);
    push('e', 1, 6, false);
    now += GPU_SCHED_HANG_US;
    push('f', 0, 5, false);
    run_all();
    CHECK(strlen(ran) == 5);

    SECTION("a composer that was given up loses what it had queued");
    again();
    a = push('a', 0, 9, true);
    composer_right = false;
    run_all();
    CHECK(!ran[0]);
    once(a, false);
    composer_right = true;
    a = push('a', 0, 9, true);
    file[0].closed = true;
    run_all();
    once(a, false);
    file[0].closed = false;

    SECTION("a file being closed: its queued jobs fail, waiting or not; no other file's");
    again();
    a = push('a', 0, 1, false), SEEN(a)->deps = false;
    b = push('b', 0, 1, false);
    struct gpu_fence *c = push('c', 1, 2, false);
    gpu_queue_cancel(&file[0]);
    run_all();
    CHECK(!strcmp(ran, "c") && !gpu_queue_busy(&file[0]));
    once(a, false), once(b, false), once(c, true);

    SECTION("a lost driver: nothing reaches it, every job ends");
    again();
    a = push('a', 0, 1, false), SEEN(a)->deps = false;
    lost = true;
    run_all();
    CHECK(!ran[0]);
    once(a, false);
    x = new_fence();
    job.owner = 1;
    CHECK(gpu_queue_push(x, &job, false) == -C3_EIO);
    once(x, false);
    lost = false;

    SECTION("who waits for the start is let go when the driver is lost with the queue's task");
    x = new_fence();
    job.size = 1, task_dead = true;
    CHECK(gpu_queue_push(x, &job, true) == -C3_EIO && !SEEN(x)->submitted);
    task_dead = false;
    run_all();
    once(x, false);
    lost = false;

    SECTION("a job that does not fit");
    x = new_fence();
    job.size = GPU_JOB_DATA + 1;
    CHECK(gpu_queue_push(x, &job, false) == -C3_EINVAL);
    once(x, false);

    CHECK(!locked && !nokill && !gpu_queue_step());
    return test_end("gpu_queue_test");
}
