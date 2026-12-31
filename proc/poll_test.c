/* TEST CODE, only in kernels built with `make TESTS=1` (-DC3_TESTS): the shell command `pollslot`, for
 * tools/proc-test.py. A process is killed while it waits in ppoll() or epoll_pwait() (`polltest wait`, user/tests),
 * which leaves its entries in the sets of kernel/poll.c. A task of this file then takes the same slot and waits for
 * a key of its own while the keys of all other bits are notified: none of that may wake it. Empty in a normal
 * build. */
#ifdef C3_TESTS
#include "c3os.h"
#include "poll.h"
#include "proc.h"

#define ROUNDS  200
#define SLEEP_MS 60
#define EARLY_MS 40             /* a sleep that ended sooner was woken */

static char candidates[4096];
static const void *key_of_bit[64];     /* a key for each of the 64 wake-up bits */

static uint64_t bit_of_candidate(const void *key)
{
    poll_begin();
    poll_watch_mark();
    poll_watch(key);
    uint64_t bit = poll_watch_since();
    poll_end();
    return bit;
}

static struct {
    const void *key;
    uint64_t    bit;
    sem_t       asleep, done;
    uint32_t    took_ms;
    bool        announced;      /* the key's own bit was notified during the sleep */
} next;

static void next_user(void *arg)
{
    poll_begin();
    poll_watch(next.key);
    uint32_t edges = poll_edges(next.bit), t0 = millis();
    sem_post(&next.asleep);
    poll_sleep(SLEEP_MS);
    next.took_ms = millis() - t0;
    next.announced = poll_edges(next.bit) != edges;
    poll_end();
    sem_post(&next.done);
}

static void notify_all_but(int skip)
{
    for (int b = 0; b < 64; b++)
        if (b != skip) poll_notify(key_of_bit[b]);
}

/* Run the next user; notify its own bit too when own is set. Returns its task id. */
static int run_next(int own_bit, bool own)
{
    next.key = key_of_bit[own_bit];
    next.bit = 1ull << own_bit;
    sem_init(&next.asleep, 0);
    sem_init(&next.done, 0);
    int id = task_create("pollnext", next_user, NULL, 8192, 2, NULL);
    if (id < 0) return id;
    sem_wait(&next.asleep);
    task_sleep(10);
    notify_all_but(own_bit);
    if (own) poll_notify(next.key);
    sem_wait(&next.done);
    return id;
}

static bool wait_until_free(int id)
{
    for (int i = 0; i < 500 && tasks[id].state != T_FREE; i++) task_sleep(10);
    return tasks[id].state == T_FREE;
}

static int rounds(struct tty *t, const char *how)
{
    char *argv[] = { "polltest", "wait", (char *)how };
    int same = 0, left = 0, strays = 0, noisy = 0, failed = 0;
    for (int r = 0; r < ROUNDS && !failed; r++) {
        uint32_t serial = 0;
        int pid = proc_spawn("polltest", 3, argv, NULL, t, &serial);
        if (pid < 0) { failed = 1; break; }
        for (int i = 0; i < 1000 && !poll_test_bits(pid); i++) task_sleep(10);
        bool waiting = poll_test_bits(pid) > 0;
        task_sleep(10);                                 /* from watching to sleeping */
        task_kill_serial(pid, serial);
        if (!waiting || task_wait(pid, serial, NULL, 10000) || !wait_until_free(pid)) { failed = 1; break; }
        bool entries = poll_test_bits(pid) > 0;
        if (r & 1) {                                    /* odd rounds: notifications drop the dead entries, */
            notify_all_but(-1);                         /* even rounds: the next wait does */
            if (poll_test_bits(pid)) failed = 1;
        }
        int id = run_next(r % 64, false);
        if (id < 0) { failed = 1; break; }
        if (id == pid) { same++; left += entries; }
        if (next.announced) noisy++;                    /* something else used this bit: says nothing */
        else if (next.took_ms < EARLY_MS) strays++;
        if (poll_test_bits(id)) failed = 1;
        wait_until_free(id);
    }
    printf("pollslot: %s: %d rounds in the same slot (%d with entries left), %d stray wake-ups, %d noisy\n",
           how, same, left, strays, noisy);
    return failed || strays || noisy > ROUNDS / 20 || same < ROUNDS - ROUNDS / 20 || left != same;
}

APP_STACK(pollslot, "", "test: a task killed in poll leaves nothing behind (TESTS build only)", 16384)
{
    int found = 0;
    for (unsigned i = 0; i < sizeof(candidates) && found < 64; i++) {
        uint64_t bit = bit_of_candidate(&candidates[i]);
        int b = __builtin_ctzll(bit);
        if (!key_of_bit[b]) { key_of_bit[b] = &candidates[i]; found++; }
    }
    if (found < 64) { printf("pollslot: only %d bits have a key\n", found); return 1; }
    /* the check can fail: a notification of its own key does wake the sleeper */
    int id = run_next(0, true);
    if (id < 0 || next.took_ms >= EARLY_MS) { printf("pollslot: the sleeper was not woken by its own key\n"); return 1; }
    wait_until_free(id);
    int bad = rounds(current_task->tty, "ppoll");
    bad |= rounds(current_task->tty, "epoll");
    printf("pollslot: %s\n", bad ? "FAILED" : "all passed");
    return bad;
}
#endif
