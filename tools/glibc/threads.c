/* Threads of x86-64's glibc: thread-local storage, a mutex, floating point kept across task switches. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define THREADS 8
#define ROUNDS  20000

static __thread long mine = 7;
static __thread char name[64];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long sum;

static void *work(void *arg)
{
    long n = (long)arg;
    double x = (double)n, step = 1.0 / (double)(n + 1);
    if (mine != 7) return "thread-local storage did not start at its initial value";
    mine = n;
    snprintf(name, sizeof(name), "thread %ld", n);
    for (int i = 0; i < ROUNDS; i++) {
        x += step;
        pthread_mutex_lock(&lock);
        sum++;
        pthread_mutex_unlock(&lock);
    }
    char expect[64];
    snprintf(expect, sizeof(expect), "thread %ld", n);
    if (mine != n || strcmp(name, expect)) return "thread-local storage was changed by another thread";
    double want = (double)n + step * ROUNDS;
    return x - want < 1e-6 && want - x < 1e-6 ? NULL : "a floating point value changed";
}

int main(void)
{
    pthread_t t[THREADS];
    int bad = 0;
    for (long i = 0; i < THREADS; i++)
        if (pthread_create(&t[i], NULL, work, (void *)i)) { puts("threads: cannot create"); return 1; }
    for (int i = 0; i < THREADS; i++) {
        void *why;
        pthread_join(t[i], &why);
        if (why) { printf("threads: %s\n", (char *)why); bad = 1; }
    }
    if (mine != 7 || sum != (long)THREADS * ROUNDS) bad = 1;
    printf("threads: %s, sum %ld\n", bad ? "FAILED" : "ok", sum);
    return bad;
}
