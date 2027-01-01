/* The guard around the engine back end (drivers/intel/render_guard.c, with igd_guard.c): what is held and refused
 * around each operation. The back end is a stand-in, and so is the part of the guard that needs the rest of the
 * kernel (igd_guard_pc.c). */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "kernel.h"
#include "ksync.h"
#include "gpu.h"
#include "c3os_syscall.h"
#include "igd_guard.h"
#include "render_guard.h"
#include "test.h"

static char done[256];
static void note(const char *s) { strncat(done, s, sizeof(done) - strlen(done) - 1); }
void kprintf(const char *fmt, ...) { }
/* The task that stays with a lost GPU loops for ever: the test leaves it after so many of its looks */
static jmp_buf left_task;
static unsigned naps, leave_after;
static bool driver_lost;                         /* the module faulted (proc/gpu.c) */
static unsigned waits, lose_after;               /* looks at the queue, and the one at which another task faults */
void task_sleep(uint32_t ms)
{
    if (ms == IGD_LOST_CHECK_MS && ++naps >= leave_after) longjmp(left_task, 1);
}
static unsigned posts;                           /* wake-ups of who waits for the turn */
static void (*while_waiting)(void);              /* what another task does meanwhile, once */
void sem_init(sem_t *s, int count) { s->count = count; }
void sem_post(sem_t *s) { s->count++; posts++; }
bool sem_wait_timeout(sem_t *s, uint32_t ms)
{
    CHECK(ms == 1);                              /* a lost driver wakes nobody: the limit stays short */
    waits++;
    if (lose_after && waits >= lose_after) driver_lost = true;
    if (while_waiting) {
        void (*fn)(void) = while_waiting;
        while_waiting = NULL;
        fn();
    }
    if (!s->count) return false;
    s->count--;
    return true;
}
static void (*lost_fn)(void *);
static unsigned lost_tasks, sync_tasks;
static bool sync_hangs;
int task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack, int prio, struct tty *tty)
{
    if (!strcmp(name, "igdsync")) {
        sync_tasks++;
        if (!sync_hangs) fn(arg);
    } else {
        lost_tasks++;
        lost_fn = fn;
    }
    return 1;
}
static int switch_to = -1;                      /* a mode switch that happens while somebody waits for the lock */
void rmutex_lock(struct rmutex *m)
{
    if (switch_to < 0) return;
    int on = switch_to;
    switch_to = -1;
    CHECK(igd_render_guard_normal(on) == 0);
}
void rmutex_unlock(struct rmutex *m) { }
static uint64_t clock_us = 1;
uint64_t platform_time_us(void) { return clock_us; }
static int reboots;
static jmp_buf rebooted;
void platform_reboot(void) { reboots++; longjmp(rebooted, 1); }
/* a timer interrupt that looks at the deadline */
#define TICK() do { if (!setjmp(rebooted)) igd_guard_tick(); } while (0)

bool gpu_driver_is_lost(void) { return driver_lost; }
static bool flush_fails, lost, root = true;
bool igd_guard_caller_is_root(void) { return root; }
bool igd_guard_quiesce(void)
{
    if (flush_fails) return false;
    igd_guard_hold(true);
    note("hold ");
    return true;
}
void igd_guard_release(void) { igd_guard_hold(false); note("release "); }
static int watches;                              /* times every core was told to keep its timer on */
bool igd_guard_flush(void) { CHECK(!igd_guard_writes_held()); note("flush "); return !flush_fails; }
void igd_guard_screen(bool show) { }
void igd_guard_restart(void) { note("restart "); }
static char told[96];
void igd_guard_notify(const char *title, const char *body) { snprintf(told, sizeof(told), "%s", body); note("notify "); }
uint32_t igd_render_pages(void) { return 100; }
static uint32_t watch_result;
static unsigned looks;
uint32_t igd_execlists_watch(struct igd_execlists *x)
{
    CHECK(igd_guard_armed());                       /* a register read may hang the machine */
    looks++;
    return watch_result;
}

static int submit_error;
static bool stoppable;                           /* what the guard was told */
/* kexec is refused while an operation is under way only where nothing would stop the GPU, or writes are held */
#define REFUSED_AS_IT_SHOULD (igd_guard_kexec_refused() == (!stoppable || igd_guard_writes_held()))
static struct igd_execlists e = { .last_ok = true };
void igd_guard_watch(void)
{
    CHECK(igd_guard_armed() && (lost || (igd_guard_writes_held() == !igd_render_guard_is_normal() && REFUSED_AS_IT_SHOULD)));
    watches++;
}
static int r_submit(void *ctx, const struct igd_job *j, struct gpu_fence *f)
{
    CHECK(igd_guard_writes_held() == !igd_render_guard_is_normal() && igd_guard_armed() && REFUSED_AS_IT_SHOULD);
    note("submit ");
    if (!submit_error) e.state = EL_READY;
    return submit_error;
}
static void r_finish(void *ctx) { CHECK(igd_guard_writes_held() == !igd_render_guard_is_normal()); note("finish "); }
static bool r_busy(void *ctx, uint64_t pml4) { return false; }
static void r_release(void *ctx, const void *file, uint32_t context) { CHECK(igd_guard_writes_held() == !igd_render_guard_is_normal()); note("drop "); if (igd_render_guard_is_normal()) e.state = EL_IDLE; }
static uint32_t r_resets(void *ctx, const void *file, uint32_t context) { return 0; }
static int r_timestamp(void *ctx, bool composer, uint64_t *value) { *value = 77; return 0; }
static const struct igd_engine real = { NULL, r_submit, r_finish, r_busy, r_release, r_resets, r_timestamp, NULL };
void igd_execlists_stop(struct igd_execlists *x) { CHECK(igd_guard_writes_held()); x->state = EL_IDLE; note("stop "); }
void igd_execlists_forget(struct igd_execlists *x, const void *file, uint32_t context) { note("forget "); }
bool igd_execlists_at_rest(const struct igd_execlists *x) { return !lost && x->state != EL_READY; }
void igd_execlists_invalidate(struct igd_execlists *e, uint64_t pml4)
{
    CHECK(igd_guard_writes_held() == !igd_render_guard_is_normal());
    note("invalidate ");
}
static bool cached = true, own = true, others;
bool igd_execlists_cached(struct igd_execlists *x, uint64_t pml4) { return cached; }
bool igd_execlists_has_image(struct igd_execlists *x, const void *file, uint32_t context)
{
    return file ? own : own || others;
}
bool igd_execlists_lost(const struct igd_execlists *e) { return lost; }

#define DID(s) (!strcmp(done, s))

static const struct igd_engine *turn_holder;
static void holder_finishes(void) { turn_holder->finish(turn_holder->ctx); }

int main(void)
{
    const struct igd_engine *g = igd_render_guard(&e, &real);
    struct igd_job job = { 0 };

    SECTION("nothing is held for what writes nothing");
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    igd_render_guard_invalidate(NULL, 0);
    CHECK(DID("forget "));
    done[0] = 0;

    SECTION("normal mode: chosen only while the GPU is free; no holds, the deadline and the kexec refusal stay");
    e.state = EL_READY;
    CHECK(igd_render_guard_normal(true) == -C3_EBUSY && !igd_render_guard_is_normal());
    e.state = EL_IDLE, done[0] = 0;
    CHECK(igd_render_guard_normal(true) == 0 && igd_render_guard_is_normal() && e.give_back);
    CHECK(DID("hold release "));                    /* what was pending went to the stick first */
    done[0] = 0;
    CHECK(g->submit(g->ctx, &job, NULL) == 0 && DID("flush submit ") && !igd_guard_writes_held() && igd_guard_armed());
    g->finish(g->ctx);
    CHECK(DID("flush submit finish ") && !igd_guard_armed() && igd_guard_kexec_refused());
    done[0] = 0;
    igd_render_guard_invalidate(NULL, 0);
    CHECK(DID("invalidate "));
    done[0] = 0;
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);       /* the back end puts the engines back itself */
    CHECK(DID("drop ") && !igd_guard_armed());
    e.state = EL_IDLE, done[0] = 0;
    root = false;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EPERM && DID(""));
    root = true;
    driver_lost = true;                             /* nothing goes to a GPU whose driver faulted */
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EIO && DID(""));
    driver_lost = false;
    CHECK(igd_render_guard_normal(false) == 0 && !e.give_back);
    done[0] = 0;

    SECTION("a submission that waits out a switch ends as the mode it then finds begins it");
    for (int to = 1; to >= 0; to--) {
        CHECK(igd_render_guard_normal(!to) == 0);
        e.state = EL_IDLE, done[0] = 0;
        switch_to = to;
        CHECK(g->submit(g->ctx, &job, NULL) == 0);
        CHECK(igd_render_guard_is_normal() == to && igd_guard_writes_held() == !to);
        g->finish(g->ctx);
        CHECK(!igd_guard_writes_held() && !igd_guard_armed());
    }
    SECTION("every way out lets the writes to the stick go");
    e.state = EL_IDLE;
    flush_fails = true, done[0] = 0;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EIO && !igd_guard_writes_held() && !igd_guard_armed());
    CHECK(igd_render_guard_normal(true) == -C3_EIO && !igd_render_guard_is_normal());
    flush_fails = false, submit_error = -C3_ENOMEM;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_ENOMEM && !igd_guard_writes_held() && !igd_guard_armed());
    submit_error = 0, done[0] = 0;

    SECTION("normal from the start: no flush, no hold; the clock is asked in normal mode only, by root");
    CHECK(igd_render_guard_normal(false) == 0);
    e.state = EL_IDLE, done[0] = 0;
    uint64_t t = 0;
    CHECK(g->timestamp(g->ctx, false, &t) == -C3_ENODEV);
    igd_render_guard_boot_normal();
    CHECK(igd_render_guard_is_normal() && e.give_back && DID(""));
    CHECK(g->timestamp(g->ctx, false, &t) == 0 && t == 77);
    root = false;
    CHECK(g->timestamp(g->ctx, false, &t) == -C3_EPERM);
    root = true;
    CHECK(g->submit(g->ctx, &job, NULL) == 0 && !igd_guard_writes_held());
    CHECK(DID("flush submit "));                    /* once before the engines are taken, nothing held */
    g->finish(g->ctx);
    done[0] = 0;
    CHECK(g->submit(g->ctx, &job, NULL) == 0 && DID("submit "));
    g->finish(g->ctx);
    CHECK(igd_render_guard_normal(false) == 0 || e.state == EL_READY);
    e.state = EL_IDLE;
    CHECK(igd_render_guard_normal(false) == 0);
    igd_guard_gpu_unsafe(false);                    /* the stand-in engine does not put itself back */
    done[0] = 0;

    SECTION("programs without root: only once allowed, and only in normal mode");
    e.state = EL_IDLE;
    igd_guard_gpu_unsafe(false);
    CHECK(igd_render_guard_normal(true) == 0);
    root = false, done[0] = 0;
    uint64_t now = 0;
    struct igd_job theirs = { .owner = 42 };
    CHECK(g->submit(g->ctx, &theirs, NULL) == -C3_EPERM && DID(""));
    igd_render_guard_programs(true);
    CHECK(g->timestamp(g->ctx, false, &now) == 0);
    CHECK(g->submit(g->ctx, &theirs, NULL) == 0);
    g->finish(g->ctx);

    SECTION("a program that keeps hanging is refused; another goes on");
    for (int i = 0; i < 3; i++) {
        CHECK(g->submit(g->ctx, &theirs, NULL) == 0);
        e.last_ok = false;
        g->finish(g->ctx);
        e.last_ok = true;
    }
    CHECK(g->submit(g->ctx, &theirs, NULL) == -C3_EIO);
    struct igd_job other = { .owner = 43 };
    CHECK(g->submit(g->ctx, &other, NULL) == 0);
    g->finish(g->ctx);
    clock_us += 61000000ull;
    CHECK(g->submit(g->ctx, &theirs, NULL) == 0);
    g->finish(g->ctx);

    SECTION("guarded mode stays for root");
    e.state = EL_IDLE;
    CHECK(igd_render_guard_normal(false) == 0);
    CHECK(g->submit(g->ctx, &theirs, NULL) == -C3_EPERM);
    igd_render_guard_programs(false);
    root = true;
    e.state = EL_IDLE;
    igd_guard_gpu_unsafe(false);
    done[0] = 0;

    SECTION("the composer submits without root, in normal mode only, and only for the submission that says so");
    struct igd_job composed = { .owner = 9, .composer = true }, plain = { .owner = 9 };
    root = false, done[0] = 0;
    CHECK(g->submit(g->ctx, &composed, NULL) == -C3_EPERM && DID(""));         /* guarded mode */
    root = true;
    CHECK(igd_render_guard_normal(true) == 0);
    root = false, done[0] = 0;
    uint64_t ts = 0;
    CHECK(g->timestamp(g->ctx, true, &ts) == 0 && ts == 77);
    CHECK(g->timestamp(g->ctx, false, &ts) == -C3_EPERM);
    CHECK(g->submit(g->ctx, &composed, NULL) == 0);
    g->finish(g->ctx);
    done[0] = 0;
    CHECK(g->submit(g->ctx, &plain, NULL) == -C3_EPERM && DID(""));            /* the role gone, or never had */
    CHECK(!igd_render_guard_has_programs());
    root = true;
    CHECK(g->submit(g->ctx, &plain, NULL) == 0);                               /* root needs no role */
    g->finish(g->ctx);
    root = false;

    SECTION("a lost GPU, a hanging composer: the flag changes nothing about the limits");
    submit_error = -C3_EIO;                                                    /* as execlists.c does when lost */
    CHECK(g->submit(g->ctx, &composed, NULL) == -C3_EIO);
    submit_error = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(g->submit(g->ctx, &composed, NULL) == 0);
        e.last_ok = false;
        g->finish(g->ctx);
        e.last_ok = true;
    }
    CHECK(g->submit(g->ctx, &composed, NULL) == -C3_EIO);
    clock_us += 61000000ull;
    root = true;
    e.state = EL_IDLE;
    CHECK(igd_render_guard_normal(false) == 0);
    igd_guard_gpu_unsafe(false);
    done[0] = 0;

    SECTION("only root submits, and nothing is held for anybody else");
    root = false;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EPERM && DID("") && !igd_guard_kexec_refused());
    root = true;

    SECTION("a submission is held from submit to finish");
    CHECK(g->submit(g->ctx, &job, NULL) == 0 && DID("hold submit "));
    CHECK(igd_guard_writes_held());
    g->finish(g->ctx);
    CHECK(DID("hold submit finish release "));
    CHECK(!igd_guard_writes_held() && !igd_guard_armed());
    CHECK(igd_guard_kexec_refused());               /* the global GTT still maps our pages */
    done[0] = 0;
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    CHECK(DID("hold drop stop release ") && !igd_guard_kexec_refused());
    done[0] = 0;

    SECTION("work that ends after its driver was lost does not allow a kexec again");
    fflush(stdout);
    for (int latched = 0; latched < 2; latched++) {     /* in a process of its own: the loss stays until a restart */
        pid_t child = fork();
        if (!child) {
            if (g->submit(g->ctx, &job, NULL)) _exit(2);
            driver_lost = true;
            if (latched) igd_guard_gpu_lost();
            else igd_guard_gpu_unsafe(true);            /* what a driver can take back: here the kexec is allowed */
            e.state = EL_IDLE;
            g->finish(g->ctx);
            _exit(igd_guard_kexec_refused());
        }
        int status = -1;
        CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == latched);
    }

    SECTION("who waits for the turn of a task that faulted in the driver does not wait for ever");
    CHECK(g->submit(g->ctx, &job, NULL) == 0);      /* it has the turn and gives it back only below */
    done[0] = 0, waits = 0, lose_after = 3;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EIO && waits == 3 && DID(""));
    driver_lost = false, lose_after = 0;
    e.state = EL_IDLE;
    g->finish(g->ctx);

    SECTION("who gives the turn back wakes who waits for it");
    CHECK(g->submit(g->ctx, &job, NULL) == 0);
    waits = 0, posts = 0, turn_holder = g, while_waiting = holder_finishes;
    CHECK(g->submit(g->ctx, &job, NULL) == 0 && waits == 1 && posts == 1);
    e.state = EL_IDLE;
    g->finish(g->ctx);
    CHECK(posts == 1);                              /* nobody waits any more */

    SECTION("a refused submission lets go at once");
    done[0] = 0, submit_error = -C3_ENODEV;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_ENODEV && DID("hold submit release "));
    CHECK(!igd_guard_kexec_refused());
    submit_error = 0;

    SECTION("the last close puts the engines back, under the guard");
    e.state = EL_READY;
    done[0] = 0;
    g->release(g->ctx, &e, 3);
    CHECK(DID("hold drop release "));
    done[0] = 0;
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    CHECK(DID("hold drop stop release "));
    done[0] = 0, e.state = EL_READY;
    igd_render_guard_invalidate(NULL, 0);
    CHECK(DID("hold invalidate release "));

    SECTION("a file the GPU holds nothing of causes no write");
    e.state = EL_READY, done[0] = 0;
    cached = false;
    igd_render_guard_invalidate(NULL, 0);
    CHECK(DID(""));
    own = false, others = true;                     /* somebody else's context still has its image */
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    CHECK(DID("forget "));
    others = false, root = false, done[0] = 0;      /* engines left taken over: not for this caller */
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    CHECK(DID("forget "));
    root = true, done[0] = 0;
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    CHECK(DID("hold drop stop release "));
    cached = own = true;
    CHECK(g->submit(g->ctx, &job, NULL) == 0);      /* taken over again, for what follows */
    g->finish(g->ctx);

    SECTION("a filesystem that cannot be flushed: the GPU is left alone");
    flush_fails = true, done[0] = 0;                /* with the engines taken over */
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EIO);
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    igd_render_guard_invalidate(NULL, 0);
    CHECK(DID("forget "));                          /* the closed file is forgotten all the same */
    CHECK(igd_guard_kexec_refused());               /* and what it had stays mapped */
    flush_fails = false;
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);       /* a later close puts the engines back */
    CHECK(!igd_guard_kexec_refused());

    SECTION("a deadline that was armed and disarmed resets nothing");
    igd_guard_arm();
    igd_guard_disarm();
    CHECK(!igd_guard_armed() && !igd_guard_late());
    clock_us += 1000ull * IGD_GUARD_STUCK_MS;
    TICK();
    CHECK(!reboots);
    igd_guard_arm();
    clock_us += 1000ull * IGD_GUARD_STUCK_MS;
    TICK();
    CHECK(reboots == 1);
    igd_guard_disarm();
    reboots = 0;

    SECTION("where a kexec stops the GPU itself, a program that holds it does not refuse the kexec");
    stoppable = true;
    igd_render_guard_stoppable(true);
    e.state = EL_IDLE, done[0] = 0;
    CHECK(igd_render_guard_normal(true) == 0);
    CHECK(g->submit(g->ctx, &job, NULL) == 0 && !igd_guard_kexec_refused());
    g->finish(g->ctx);
    CHECK(e.state == EL_READY && !igd_guard_kexec_refused());
    done[0] = 0;

    SECTION("an engine that cannot be reset: kexec stays refused, the machine restarts");
    CHECK(g->submit(g->ctx, &job, NULL) == 0);
    lost = true;
    g->finish(g->ctx);
    CHECK(igd_guard_kexec_refused() && !igd_guard_writes_held());
    CHECK(!igd_guard_armed() && lost_tasks == 1 && lost_fn);
    CHECK(g->lost(g->ctx));
    e.state = EL_LOST;

    SECTION("a lost GPU: no more work, by the guard itself");
    done[0] = 0, watches = 0;
    uint64_t when = 0;
    CHECK(g->submit(g->ctx, &job, NULL) == -C3_EIO && DID("") && !igd_guard_armed());
    CHECK(g->timestamp(g->ctx, false, &when) == -C3_EIO);
    e.state = EL_READY;                             /* refused whatever the back end says */
    g->release(g->ctx, &e, IGD_ALL_CONTEXTS);
    igd_render_guard_invalidate(NULL, 0);
    CHECK(DID("forget ") && !watches);
    e.state = EL_LOST;

#if !IGD_LOST_RESTART
    SECTION("the machine stays up: one flush, one notification, then looks under the deadline");
    done[0] = 0, leave_after = 3, naps = looks = sync_tasks = 0;
    if (!setjmp(left_task)) lost_fn(NULL);
    CHECK(DID("flush notify ") && strstr(told, "restart the computer"));
    CHECK(looks == 3 && watches == 3 && sync_tasks == 1 && !igd_guard_armed() && !reboots);
    CHECK(igd_guard_kexec_refused());

    static const struct { uint32_t found; const char *what; } why[] = {
        { EL_WATCH_RUNNING, "an engine that still runs" }, { EL_WATCH_FAULT, "a fault after the loss" },
        { EL_WATCH_GGTT, "a global GTT entry that changed" } };
    for (unsigned i = 0; i < sizeof(why) / sizeof(why[0]); i++) {
        SECTION(why[i].what);
        igd_guard_disarm();
        done[0] = 0, leave_after = 100, naps = looks = 0, sync_hangs = false;
        watch_result = why[i].found;
        if (!setjmp(left_task)) lost_fn(NULL);
        CHECK(looks == 1 && strstr(done, "notify flush notify restart ") && strstr(told, "Save your work"));
        CHECK(igd_guard_armed());                   /* the last resort, should the restart hang */
    }
    SECTION("a flush that hangs does not keep the user from being told, and is not started again");
    igd_guard_disarm();
    done[0] = 0, leave_after = 1, naps = sync_tasks = 0, sync_hangs = true, watch_result = 0;
    if (!setjmp(left_task)) lost_fn(NULL);
    CHECK(DID("notify ") && sync_tasks == 1);
    leave_after = 1, naps = 0, done[0] = 0;
    if (!setjmp(left_task)) lost_fn(NULL);
    CHECK(DID("notify ") && sync_tasks == 1);
    watch_result = EL_WATCH_GGTT, naps = 0;
    if (!setjmp(left_task)) lost_fn(NULL);
#else
    SECTION("a test build restarts after its minute, without looking");
    done[0] = 0, looks = watches = 0;
    lost_fn(NULL);
    CHECK(DID("flush notify restart ") && !looks && watches == 1 && igd_guard_armed());
#endif

    SECTION("nothing moves or cancels the last resort");
    CHECK(igd_guard_armed());
    igd_guard_disarm();
    CHECK(igd_guard_armed());
    igd_guard_arm();                                /* would end 60 s from now; the last resort ends later */
    igd_guard_step();
    clock_us += 1000ull * IGD_GUARD_STUCK_MS;
    TICK();
    CHECK(!reboots);
    clock_us += 1000ull * (IGD_LOST_SYNC_MS + IGD_GUARD_RESTART_MS);
    TICK();
    CHECK(reboots == 1);
    return test_end("render_guard_test");
}
