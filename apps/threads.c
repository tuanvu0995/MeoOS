/* Two worker threads and the main thread share a counter. Try: threads
 * Shows: threads, a mutex, and that a busy loop in one thread does not stop the others. */
#include "c3os.h"

static mutex_t lock;
static uint32_t counter;
static volatile bool busy_done;

static void worker(void *arg)
{
    for (int i = 0; i < 5; i++) {
        mutex_lock(&lock);
        counter++;
        printf("  worker %s: counter = %u\n", (const char *)arg, (unsigned)counter);
        mutex_unlock(&lock);
        sleep_ms(200);
    }
}

static void busy(void *arg)
{
    uint32_t until = millis() + 1500;
    while (millis() < until) { }        /* burns CPU on purpose */
    busy_done = true;
}

APP(threads, "", "example: threads and a mutex")
{
    mutex_init(&lock);
    counter = 0;
    busy_done = false;
    int a = thread_start(worker, "A"), b = thread_start(worker, "B");
    int c = thread_start_ex("busy", busy, NULL, 1024, 1);
    if (a < 0 || b < 0 || c < 0) { puts("threads: cannot start a thread"); return 1; }
    while (thread_running(a) || thread_running(b)) sleep_ms(50);
    printf("workers finished with counter = %u while a third thread was busy-looping (%s)\n", (unsigned)counter,
           busy_done ? "it is done too" : "still running");
    return 0;       /* a thread that is still running ends together with the app */
}
