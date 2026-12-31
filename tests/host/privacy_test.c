/* kernel/privacy.c on the build machine: counting, the hold time, a full table, several threads */
#include <pthread.h>
#include "kernel.h"
#include "privacy.h"
#include "test.h"

static pthread_mutex_t klock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t now = 1000000;
static int wakes;
void gui_wake(void) { __atomic_add_fetch(&wakes, 1, __ATOMIC_RELAXED); }

irq_state_t arch_irq_save(void) { pthread_mutex_lock(&klock); return 0; }
void arch_irq_restore(irq_state_t f) { (void)f; pthread_mutex_unlock(&klock); }
uint64_t platform_time_us(void) { return now; }
size_t priv_test_strlcpy(char *d, const char *s, size_t n) { return (size_t)snprintf(d, n, "%s", s); }

static char ids[PRIV_ENTRIES + 1][PRIV_ID_MAX];
static int active(int kind) { return privacy_active(kind, ids, PRIV_ENTRIES + 1); }
static void later(uint32_t ms) { now += (uint64_t)ms * 1000; }

static void counting(void)
{
    SECTION("counting");
    CHECK(active(PRIV_CAMERA) == 0);
    privacy_begin(PRIV_CAMERA, "meet", 1000);
    privacy_begin(PRIV_CAMERA, "meet", 1000);
    CHECK(active(PRIV_CAMERA) == 1 && !strcmp(ids[0], "meet"));
    CHECK(active(PRIV_MICROPHONE) == 0);
    privacy_end(PRIV_CAMERA, "meet", 1000);
    later(10000);
    CHECK(active(PRIV_CAMERA) == 1);            /* one of two begins is still open */
    privacy_begin(PRIV_CAMERA, "meet", 1001);   /* another user: counted apart, listed once */
    CHECK(active(PRIV_CAMERA) == 1);
    privacy_end(PRIV_CAMERA, "meet", 1000);
    later(10000);
    CHECK(active(PRIV_CAMERA) == 1);
    privacy_end(PRIV_CAMERA, "meet", 1001);
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_CAMERA) == 0);
    privacy_end(PRIV_CAMERA, "meet", 1001);     /* an end without a begin changes nothing */
    CHECK(active(PRIV_CAMERA) == 0);
    privacy_begin(PRIV_CAMERA, "meet", 1001);
    CHECK(active(PRIV_CAMERA) == 1);
    privacy_end(PRIV_CAMERA, "meet", 1001);
    later(PRIV_HOLD_MS);
}

static void hold_and_version(void)
{
    SECTION("hold time and version");
    uint32_t v = privacy_version();
    CHECK(privacy_version() == v);
    int w = wakes;
    CHECK(privacy_next_ms() == UINT32_MAX);     /* nothing is held: nothing to wake for */
    privacy_begin(PRIV_SCREEN, "shot", 0);
    CHECK(privacy_version() != v && wakes == w + 1);
    privacy_end(PRIV_SCREEN, "shot", 0);
    CHECK(wakes == w + 2 && privacy_next_ms() == PRIV_HOLD_MS);
    v = privacy_version();
    later(PRIV_HOLD_MS - 1);
    CHECK(active(PRIV_SCREEN) == 1 && !strcmp(ids[0], "shot"));
    CHECK(privacy_version() == v);
    later(1);
    CHECK(privacy_version() != v);              /* the end of the hold time is a change */
    CHECK(active(PRIV_SCREEN) == 0);
}

static void arguments(void)
{
    SECTION("names and arguments");
    privacy_begin(-1, "x", 0);
    privacy_begin(PRIV_KINDS, "x", 0);
    CHECK(privacy_active(-1, NULL, 0) == 0 && privacy_active(PRIV_KINDS, NULL, 0) == 0);
    const char *longname = "org.example.a-very-long-application-identifier";
    privacy_begin(PRIV_MICROPHONE, longname, 0);
    privacy_begin(PRIV_MICROPHONE, NULL, 0);
    CHECK(privacy_active(PRIV_MICROPHONE, NULL, 0) == 2);
    CHECK(active(PRIV_MICROPHONE) == 2);
    CHECK(strlen(ids[0]) == PRIV_ID_MAX - 1 && !strncmp(ids[0], longname, PRIV_ID_MAX - 1));
    CHECK(!strcmp(ids[1], "unknown"));
    privacy_end(PRIV_MICROPHONE, longname, 0);
    privacy_end(PRIV_MICROPHONE, "", 0);
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_MICROPHONE) == 0);
}

static void full_table(void)
{
    SECTION("full table");
    char name[PRIV_ID_MAX];
    for (int i = 0; i < PRIV_ENTRIES + 3; i++) {
        snprintf(name, sizeof(name), "app%d", i);
        privacy_begin(PRIV_CAMERA, name, 0);
    }
    privacy_begin(PRIV_SCREEN, "late", 0);                  /* no slot at all for this kind */
    CHECK(active(PRIV_CAMERA) == PRIV_ENTRIES + 1);
    CHECK(!strcmp(ids[PRIV_ENTRIES], PRIV_OTHERS));
    CHECK(active(PRIV_SCREEN) == 1 && !strcmp(ids[0], PRIV_OTHERS));
    for (int i = 0; i < PRIV_ENTRIES; i++) {                /* the named ones end: the three others remain */
        snprintf(name, sizeof(name), "app%d", i);
        privacy_end(PRIV_CAMERA, name, 0);
    }
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_CAMERA) == 1 && !strcmp(ids[0], PRIV_OTHERS));
    for (int i = PRIV_ENTRIES; i < PRIV_ENTRIES + 3; i++) {
        snprintf(name, sizeof(name), "app%d", i);
        CHECK(active(PRIV_CAMERA) >= 1);
        privacy_end(PRIV_CAMERA, name, 0);
    }
    privacy_end(PRIV_SCREEN, "late", 0);
    CHECK(active(PRIV_CAMERA) == 1 && active(PRIV_SCREEN) == 1);    /* held */
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_CAMERA) == 0 && active(PRIV_SCREEN) == 0);

    /* a held entry gives its slot to a new app; its kind stays on for the rest of its time */
    privacy_begin(PRIV_CAMERA, "gone", 0);
    privacy_end(PRIV_CAMERA, "gone", 0);
    for (int i = 0; i < PRIV_ENTRIES; i++) {
        snprintf(name, sizeof(name), "mic%d", i);
        privacy_begin(PRIV_MICROPHONE, name, 0);
    }
    CHECK(active(PRIV_CAMERA) == 1 && !strcmp(ids[0], PRIV_OTHERS));
    CHECK(active(PRIV_MICROPHONE) == PRIV_ENTRIES);
    for (int i = 0; i < PRIV_ENTRIES; i++) {
        snprintf(name, sizeof(name), "mic%d", i);
        privacy_end(PRIV_MICROPHONE, name, 0);
    }
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_CAMERA) == 0 && active(PRIV_MICROPHONE) == 0);
}

#define THREADS 4
#define ROUNDS  5000
static void *worker(void *arg)
{
    int t = (int)(intptr_t)arg;
    char name[PRIV_ID_MAX];
    for (int i = 0; i < ROUNDS; i++) {
        snprintf(name, sizeof(name), "w%d-%d", t, i % 7);     /* more names than the table holds */
        privacy_begin(PRIV_CAMERA, name, t);
        privacy_end(PRIV_CAMERA, name, t);
    }
    return NULL;
}

static void threads(void)
{
    SECTION("several threads");
    privacy_begin(PRIV_CAMERA, "stays", 0);
    pthread_t th[THREADS];
    for (int t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, worker, (void *)(intptr_t)t);
    for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_CAMERA) == 1 && !strcmp(ids[0], "stays"));   /* every pair balanced out */
    privacy_end(PRIV_CAMERA, "stays", 0);
    later(PRIV_HOLD_MS);
    CHECK(active(PRIV_CAMERA) == 0);
}

int main(void)
{
    counting();
    hold_and_version();
    arguments();
    full_table();
    threads();
    return test_end("privacy_test");
}
