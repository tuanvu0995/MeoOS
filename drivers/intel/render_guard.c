/* render_guard.h. Root, the composer and, once allowed, every program may submit. Around each GPU operation a deadline resets a stuck machine; an engine that
 * could not be reset is lost: nothing more is done with it, kexec stays refused, and the user is told (lost_task()). Where nothing stops the GPU before a kexec (a build
 * without the display driver), kexec is also refused for as long as the global GTT maps a page of the driver's. After the last program has closed the device the engines are put back. That is normal
 * mode. Guarded mode also holds the writes to the boot stick and announces each step.
 */
#include "kernel.h"
#include "ksync.h"
#include "gpu.h"
#include "c3os_syscall.h"
#include "igd_guard.h"
#include "render_guard.h"
#include "render.h"
#include "turns.h"
#include "hal.h"

static struct igd_execlists *engines;
static const struct igd_engine *real;
static struct igd_engine guarded;
static struct rmutex lock = RMUTEX_INIT;       /* one operation at a time; taken before the engine's lock */
static bool gone;                               /* the GPU is lost: set once, nothing more is done with it */
/* the flush that lost_task() waits for, made by a task of its own since a stick that hangs would hang it */
static bool syncing;
static volatile bool synced, synced_ok;
static bool stoppable;                          /* a kexec stops the GPU itself (igd_execlists_shutdown()) */
static bool normal;                             /* set by igd_render_guard_normal(); guarded at boot */
/* How the operation under way was begun, and so how it ends. The mode is read only with 'lock' held: a caller that
 * waited for a mode switch gets the mode that the switch left. */
static bool holding;
static bool programs;                           /* programs without root may submit (igd_render_guard_programs()) */
/* Whose turn it is, and who keeps hanging the engine */
static struct igd_turns turns;
static struct rmutex turns_lock = RMUTEX_INIT;
static int place = -1;                          /* in the queue, of the operation under way */
static uint32_t owner;
static uint64_t began;
static void (*guard_step)(void *ctx, const char *what);

#define say(...)    kprintf("[igd-render] " __VA_ARGS__)

static void sync_task(void *arg)
{
    synced_ok = igd_guard_flush();
    synced = true;
}

/* Everything onto the stick, waited for IGD_LOST_SYNC_MS at most. A flush still under way is not started again. */
static void sync_bounded(void)
{
    if (!syncing) {
        synced = false;
        syncing = task_create("igdsync", sync_task, NULL, 8192, 2, NULL) >= 0;
    }
    for (unsigned ms = 0; syncing && !synced && ms < IGD_LOST_SYNC_MS; ms += 100) task_sleep(100);
    if (synced) syncing = false;
    if (!synced || !synced_ok) say("the filesystem could not be flushed\n");
}

static void restart_now(const char *why)
{
    say("THE GPU IS LOST AND %s: the machine restarts in %u s. Fetch this log now.\n", why,
        IGD_GUARD_RESTART_MS / 1000);
    /* should the flush or the orderly restart not get there */
    igd_guard_last_resort(IGD_LOST_SYNC_MS + 2 * IGD_GUARD_RESTART_MS);
    igd_guard_watch();                                  /* idle cores may have stopped ticking since the disarm */
    sync_bounded();
    igd_guard_notify("Graphics stopped", "The computer restarts in one minute. Save your work now.");
    for (unsigned left = IGD_GUARD_RESTART_MS / 1000; left; left -= 10) {
        say("restart in %u s\n", left);
        task_sleep(10000);
    }
    say("restarting\n");
    igd_guard_restart();
}

/* One look at a lost GPU, under the deadline like any other operation: a register read may hang the machine */
static uint32_t look(void)
{
    rmutex_lock(&lock);
    igd_guard_arm();
    igd_guard_watch();
    uint32_t found = igd_execlists_watch(engines);
    igd_guard_disarm();
    rmutex_unlock(&lock);
    return found;
}

/* A GPU that could not be reset may still write memory it was given. None of that memory is reused, so the machine
 * can stay up for the user to save and restart, as long as the GPU stays quiet. */
static void lost_task(void *arg)
{
    say("THE GPU IS LOST: nothing runs on it until a restart; %u KB of buffers and tables stay taken\n",
        (unsigned)(igd_render_pages() * (RENDER_PAGE / 1024)));
    if (IGD_LOST_RESTART) {
        restart_now("THIS IS A TEST BUILD");
        return;
    }
    sync_bounded();
    igd_guard_notify("Graphics stopped", "Save your work, then restart the computer.");
    for (;;) {
        uint32_t found = look();
        if (found) {
            restart_now(found & EL_WATCH_RUNNING ? "AN ENGINE STILL RUNS" :
                        found & EL_WATCH_FAULT ? "IT FAULTED AGAIN" : "OUR GLOBAL GTT ENTRIES CHANGED");
            return;
        }
        task_sleep(IGD_LOST_CHECK_MS);
    }
}

static void after(void)
{
    bool lost = igd_execlists_lost(engines);
    /* kexec is refused for a lost GPU, and where nothing would stop it, while the global GTT maps our pages */
    igd_guard_gpu_unsafe(lost || (!stoppable && !igd_execlists_at_rest(engines)));
    if (lost && !gone) {
        gone = true;
        /* without a task nothing would look at the GPU: restart, as a test build does */
        if (task_create("igdlost", lost_task, NULL, 8192, 2, NULL) < 0) restart_now("NO TASK CAN WATCH IT");
    }
}

/* Before anything is written to the GPU, 'lock' held. Normal mode keeps the deadline (a machine stuck for 60 s is
 * reset), the restart of a lost GPU and the refusal of kexec. It does not hold the writes to the stick, pause, or
 * take the screen. False: the GPU is lost, or the stick could not be flushed; nothing is held and nothing may be
 * written. */
static bool begin(void)
{
    if (gone || gpu_driver_is_lost()) {
        say("the GPU is lost: no more work for it until the machine restarts\n");
        return false;
    }
    holding = !normal;
    /* Normal mode holds nothing, but the first take-over of the engines is where a hard hang is most likely: what
     * programs have written so far gets to the stick before it. A flush that fails does not stop a program. */
    if (!holding && engines->state == EL_IDLE && !engines->refusal && !igd_guard_flush()) say("the filesystem could not be flushed\n");
    if (holding) {
        say("flush the filesystem and the log, then hold every write to the stick\n");
        if (!igd_guard_quiesce()) {
            say("the filesystem could not be flushed: not touching the GPU\n");
            holding = false;
            return false;
        }
    }
    if (!stoppable || holding) igd_guard_gpu_unsafe(true);
    igd_guard_arm();
    igd_guard_watch();
    if (holding) igd_guard_screen(true);
    return true;
}

/* The one way out after begin(), 'lock' still held: whatever was held is let go */
static void end(void)
{
    if (holding) igd_guard_screen(false);
    igd_guard_disarm();
    if (holding) {
        holding = false;
        igd_guard_release();
        say("writes to the stick released\n");
    }
    after();
}

/* 'lock' is taken in submit and given back in finish */
static bool allowed_caller(bool composer)
{
    return igd_guard_caller_is_root() || ((programs || composer) && normal);
}

static sem_t turn_given[TURNS_SLOTS];           /* by place in the queue: posted when somebody gives the turn back */

/* A place in the queue, held until it is this program's turn. -1: the queue is full, the lock decides alone. A
 * task that faulted in the driver keeps its turn for ever: then nobody waits, and begin() refuses the work. */
static int wait_turn(uint32_t key, bool composer)
{
    rmutex_lock(&turns_lock);
    int at = turns_join(&turns, key, platform_time_us(), composer);
    if (at >= 0) sem_init(&turn_given[at], 0);
    bool mine = at < 0 || turns_start(&turns, at, platform_time_us());
    rmutex_unlock(&turns_lock);
    while (!mine && !gpu_driver_is_lost()) {
        sem_wait_timeout(&turn_given[at], 1);   /* the limit: a lost driver and stale waiters announce nothing */
        rmutex_lock(&turns_lock);
        mine = turns_start(&turns, at, platform_time_us());
        rmutex_unlock(&turns_lock);
    }
    return at;
}

static void give_turn(int at, uint64_t used_us)
{
    if (at < 0) return;
    rmutex_lock(&turns_lock);
    turns_end(&turns, at, used_us);
    for (int i = 0; i < TURNS_SLOTS; i++)
        if (turns.waiter[i].used) sem_post(&turn_given[i]);
    rmutex_unlock(&turns_lock);
}

/* 'lock' is taken in submit and given back in finish */
static int submit(void *ctx, const struct igd_job *job, struct gpu_fence *fence)
{
    if (!allowed_caller(job->composer)) {
        say("programs without root may not submit\n");
        return -C3_EPERM;
    }
    rmutex_lock(&turns_lock);
    bool refused = turns_refused(&turns, job->owner, platform_time_us());
    rmutex_unlock(&turns_lock);
    if (refused) return -C3_EIO;                /* it hung the engine too often: it waits a minute */
    int at = wait_turn(job->owner, job->composer);
    rmutex_lock(&lock);
    int err = -C3_EIO;
    if (begin()) {
        uint64_t start = platform_time_us();
        err = real->submit(real->ctx, job, fence);
        if (!err) {
            place = at, owner = job->owner, began = start;
            return 0;
        }
        end();
    }
    rmutex_unlock(&lock);
    give_turn(at, 0);
    return err;
}

static void finish(void *ctx)
{
    real->finish(real->ctx);
    uint64_t now = platform_time_us(), used = now - began;
    bool ran = engines->last_ok;
    uint32_t who = owner;
    int at = place;
    end();
    rmutex_unlock(&lock);
    if (!ran) {
        rmutex_lock(&turns_lock);
        turns_hung(&turns, who, now);
        rmutex_unlock(&turns_lock);
    }
    give_turn(at, used);
}

static bool busy(void *ctx, uint64_t pml4) { return real->busy(real->ctx, pml4); }

/* Nothing has been written yet: nothing to take back */
static bool touched(void) { return engines->state == EL_READY; }

/* A file the GPU holds nothing of causes no register write. The exception: engines that are still taken over with no
 * context left (an earlier close could not put them back), which root's next close does. */
static bool ours(const void *file, uint32_t context)
{
    return igd_execlists_has_image(engines, file, context) ||
           (!igd_execlists_has_image(engines, NULL, IGD_ALL_CONTEXTS) && igd_guard_caller_is_root());
}

static void release(void *ctx, const void *file, uint32_t context)
{
    /* asked without the lock first: a file with nothing on the GPU does not wait for another's batch */
    if (touched() && ours(file, context)) {
        rmutex_lock(&lock);
        bool done = touched() && ours(file, context) && begin();
        if (done) {
            real->release(real->ctx, file, context);        /* in normal mode this puts the engines back */
            if (holding && context == IGD_ALL_CONTEXTS) igd_execlists_stop(engines);
            end();
        }
        rmutex_unlock(&lock);
        if (done) return;
    }
    igd_execlists_forget(engines, file, context);
}

/* The engine's clock, in normal mode only: asking it wakes the GPU */
static int timestamp(void *ctx, bool composer, uint64_t *value)
{
    if (!allowed_caller(composer)) return -C3_EPERM;
    rmutex_lock(&lock);
    int err = gone || gpu_driver_is_lost() ? -C3_EIO
              : normal && real->timestamp ? real->timestamp(real->ctx, composer, value) : -C3_ENODEV;
    rmutex_unlock(&lock);
    return err;
}

static uint32_t resets(void *ctx, const void *file, uint32_t context) { return real->resets(real->ctx, file, context); }
static bool is_lost(void *ctx) { return gone || igd_execlists_lost(engines); }

void igd_render_guard_invalidate(void *ctx, uint64_t pml4)
{
    /* only an address space that has run something can be cached: a caller that may not submit causes no write */
    if (!touched() || !igd_execlists_cached(engines, pml4)) return;
    rmutex_lock(&lock);
    if (touched() && igd_execlists_cached(engines, pml4) && begin()) {
        igd_execlists_invalidate(engines, pml4);
        end();
    }
    rmutex_unlock(&lock);
}

int igd_render_guard_normal(bool on)
{
    int err = 0;
    rmutex_lock(&lock);
    if (on != normal && !igd_execlists_at_rest(engines)) err = -C3_EBUSY;   /* a program holds the GPU */
    else if (on != normal) {
        /* what is on the way to the stick gets there before the writes stop being held */
        if (on && !igd_guard_quiesce()) err = -C3_EIO;
        else {
            if (on) igd_guard_release(), guard_step = engines->hw.step, engines->hw.step = NULL;
            else engines->hw.step = guard_step;
            engines->give_back = on;
            normal = on;
            say("%s mode\n", on ? "normal" : "guarded");
        }
    }
    rmutex_unlock(&lock);
    return err;
}

void igd_render_guard_boot_normal(void)
{
    guard_step = engines->hw.step, engines->hw.step = NULL;
    engines->give_back = true;
    normal = true;
}

bool igd_render_guard_is_normal(void) { return normal; }

void igd_render_guard_stoppable(bool on) { stoppable = on; }

void igd_render_guard_programs(bool on)
{
    rmutex_lock(&lock);
    programs = on;
    say("%s may submit\n", on ? "programs with the gpu permission" : "root only");
    rmutex_unlock(&lock);
}

bool igd_render_guard_has_programs(void) { return programs; }

const struct igd_engine *igd_render_guard(struct igd_execlists *e, const struct igd_engine *engine)
{
    engines = e;
    real = engine;
    guarded = (struct igd_engine){ .ctx = e, .submit = submit, .finish = finish, .busy = busy, .release = release,
                                   .resets = resets, .timestamp = timestamp, .lost = is_lost };
    return &guarded;
}
