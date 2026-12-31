/* TEST PROGRAM (make TESTS=1, tools/proc-test.py): the threads of the C library (include/c3thread.h).
 *
 *   threadlibtest            all checks, one line each, then "threadlibtest: all passed"
 *   threadlibtest exit       exit() while threads work, sleep and wait for a lock */
#include "c3os.h"
#include "c3thread.h"
#include "c3os_syscall.h"

#define THREADS 8
#define ROUNDS  2000

static struct c3_mutex lock, held;
static struct c3_cond changed, never;
static struct c3_once once;
static int counter, once_runs, arrived, turn, damaged, wrong_errno;

static int failed;
static void check(const char *what, bool ok)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static void first_time(void) { once_runs++; }

static void *work(void *arg)
{
    int me = (int)(uintptr_t)arg;
    c3_once(&once, first_time);
    for (int i = 0; i < ROUNDS; i++) {          /* the heap under load: every block keeps what was written */
        size_t n = 16 + (size_t)((i * 37 + me * 101) % 3000);
        unsigned char *p = malloc(n);
        if (!p) { __atomic_add_fetch(&damaged, 1, __ATOMIC_RELAXED); continue; }
        memset(p, me + 1, n);
        unsigned char *q = realloc(p, n + 200);
        if (q) p = q;
        for (size_t k = 0; k < n; k += 64) if (p[k] != me + 1) __atomic_add_fetch(&damaged, 1, __ATOMIC_RELAXED);
        free(p);
        c3_mutex_lock(&lock);
        counter++;
        c3_mutex_unlock(&lock);
    }
    /* all arrive, then take turns in order: broadcast and waiting in a loop */
    c3_mutex_lock(&lock);
    arrived++;
    c3_cond_broadcast(&changed);
    while (arrived < THREADS || turn != me) c3_cond_wait(&changed, &lock);
    turn++;
    c3_cond_broadcast(&changed);
    c3_mutex_unlock(&lock);
    /* errno is this thread's own */
    if (me == 0) { if (malloc((size_t)-1) || errno != C3_ENOMEM) wrong_errno = 1; }
    else if (errno) wrong_errno = 1;
    return (void *)(uintptr_t)(me + 100);
}

static void *spin(void *arg)
{
    for (;;) { free(malloc(64)); }
    return arg;
}
static void *wait_lock(void *arg) { c3_mutex_lock(&held); return arg; }
static void *wait_cond(void *arg)
{
    c3_mutex_lock(&lock);
    for (;;) c3_cond_wait(&never, &lock);
    return arg;
}

static int end_with_threads(void)
{
    struct c3_thread *t[4];
    c3_mutex_lock(&held);
    void *(*const fn[4])(void *) = { spin, spin, wait_lock, wait_cond };
    for (int i = 0; i < 4; i++)
        if (c3_thread_create(&t[i], fn[i], NULL, 0)) return 1;
    sleep_ms(100);
    printf("threadlibtest: ending\n");
    exit(0);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "exit")) return end_with_threads();
    int cores = c3_cores();
    printf("threadlibtest: %d cores\n", cores);
    check("the errno of a process without threads", errno == 0);

    struct c3_thread *t[THREADS];
    int made = 0;
    while (made < THREADS && !c3_thread_create(&t[made], work, (void *)(uintptr_t)made, 64 * 1024)) made++;
    check("eight threads are made", made == THREADS);
    if (made != THREADS) return 1;
    bool results = true;
    for (int i = 0; i < THREADS; i++) results &= (uintptr_t)c3_thread_join(t[i]) == (uintptr_t)(i + 100);
    check("join returns what each thread returned", results);
    check("the mutex counts every round", counter == THREADS * ROUNDS);
    check("the heap keeps every block", damaged == 0);
    check("once runs once", once_runs == 1);
    check("threads take turns through a condition variable", turn == THREADS);
    check("errno is each thread's own", !wrong_errno);
    check("a mutex is free after all that", c3_mutex_trylock(&lock) && !c3_mutex_trylock(&lock));
    c3_mutex_unlock(&lock);
    printf(failed ? "threadlibtest: FAILED\n" : "threadlibtest: all passed\n");
    return failed;
}
