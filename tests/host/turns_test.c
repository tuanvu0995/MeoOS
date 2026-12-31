/* Host test of how programs share the GPU (drivers/intel/turns.c). */
#include <string.h>
#include "turns.h"
#include "test.h"

static struct igd_turns s;

static void test_memory(void)
{
    SECTION("memory per program");
    memset(&s, 0, sizeof(s));
    CHECK(turns_take(&s, 1, 60, 100) && !turns_take(&s, 1, 50, 100) && turns_take(&s, 2, 100, 100));
    turns_give(&s, 1, 60);
    CHECK(turns_take(&s, 1, 100, 100) && !turns_take(&s, 3, ~0ull, 100));
    for (uint32_t k = 10; k < 10 + TURNS_OWNERS - 3; k++) CHECK(turns_take(&s, k, 1, 100));
    CHECK(turns_take(&s, 500, 1, 100));                     /* program 3 held nothing: its entry is taken */
    CHECK(!turns_take(&s, 501, 1, 100));                    /* all the others hold memory */
    turns_give(&s, 10, 1);
    CHECK(turns_take(&s, 501, 1, 100));
}

/* One batch of 'key' that takes 'us', while 'other' waits all the time */
static void test_turns(void)
{
    SECTION("turns: a busy program cannot stall another");
    memset(&s, 0, sizeof(s));
    uint64_t now = 1;
    int hog = turns_join(&s, 1, now, false), small = turns_join(&s, 2, now, false);
    CHECK(turns_start(&s, hog, now) && !turns_start(&s, small, now));
    unsigned served[3] = { 0 };
    int waiting[3] = { 0, -1, small }, running = hog;
    uint32_t who = 1;
    for (int k = 0; k < 6000; k++) {
        /* the running one ends and at once asks again; the other has been asking all along */
        uint32_t other = who == 1 ? 2 : 1;
        uint64_t used = who == 1 ? 1900000 : 1000;
        turns_end(&s, running, used);
        now += used;
        s.waiter[waiting[other]].seen = now;
        waiting[who] = turns_join(&s, who, now, false);
        uint32_t first = turns_start(&s, waiting[1], now) ? 1 : turns_start(&s, waiting[2], now) ? 2 : 0;
        CHECK(first);
        who = first, running = waiting[first], served[first]++;
    }
    CHECK(served[2] >= 5900 && served[1] >= 1 && served[1] < 10);   /* by GPU time, not by count */

    SECTION("turns: equals take them in order of arrival; a program that was away gets no credit");
    memset(&s, 0, sizeof(s));
    int a = turns_join(&s, 1, 0, false), b = turns_join(&s, 2, 0, false);
    CHECK(!turns_start(&s, b, 0) && turns_start(&s, a, 0));
    turns_end(&s, a, 100);
    CHECK(turns_start(&s, b, 0));
    turns_end(&s, b, 100);
    for (int k = 0; k < 1000; k++) { a = turns_join(&s, 1, k, false); CHECK(turns_start(&s, a, k)); turns_end(&s, a, 100); }
    int late = turns_join(&s, 3, 1000, false);
    a = turns_join(&s, 1, 1000, false);
    CHECK(turns_start(&s, late, 1000) && !turns_start(&s, a, 1000));
    turns_end(&s, late, 100000);
    late = turns_join(&s, 3, 1000, false);
    CHECK(!turns_start(&s, late, 1000) && turns_start(&s, a, 1000));
    turns_end(&s, a, 1), turns_end(&s, late, 1);

    SECTION("turns: a waiter that went away holds nobody up; a full queue says so");
    memset(&s, 0, sizeof(s));
    int gone = turns_join(&s, 1, 0, false);
    int stays = turns_join(&s, 2, 0, false);
    CHECK(gone >= 0 && !turns_start(&s, stays, 0) && turns_start(&s, stays, TURNS_STALE_US));
    turns_end(&s, stays, 1);
    memset(&s, 0, sizeof(s));
    for (int i = 0; i < TURNS_WAITERS; i++) CHECK(turns_join(&s, 7, 0, false) == i);
    CHECK(turns_join(&s, 8, 0, false) == -1 && turns_join(&s, 8, TURNS_STALE_US, false) >= 0);
}

/* The composer's ('first') against two programs that always have a batch waiting */
static void test_composer(void)
{
    SECTION("the composer's goes first, however much GPU time it has had");
    memset(&s, 0, sizeof(s));
    int a = turns_join(&s, 1, 0, false), c = turns_join(&s, 9, 0, true);
    CHECK(!turns_start(&s, a, 0) && turns_start(&s, c, 0));
    turns_end(&s, c, 1000000);
    c = turns_join(&s, 9, 0, true);
    CHECK(!turns_start(&s, a, 0) && turns_start(&s, c, 0));
    CHECK(!turns_start(&s, a, 0));                          /* one batch at a time, its own too */
    turns_end(&s, c, 1);
    CHECK(turns_start(&s, a, 0) && s.floor == 0);
    turns_end(&s, a, 1);

    SECTION("the composer's cannot starve the others: one of theirs after TURNS_FIRST_RUN of its own");
    memset(&s, 0, sizeof(s));
    int waiting[3] = { turns_join(&s, 9, 0, true), turns_join(&s, 1, 0, false), turns_join(&s, 2, 0, false) };
    unsigned served[3] = { 0 }, run = 0, longest = 0;
    for (int k = 0; k < 1000; k++) {
        int got = -1;
        for (int i = 0; i < 3 && got < 0; i++)
            if (turns_start(&s, waiting[i], 0)) got = i;
        CHECK(got >= 0);
        served[got]++;
        run = got ? 0 : run + 1;
        if (run > longest) longest = run;
        turns_end(&s, waiting[got], 1000);
        waiting[got] = turns_join(&s, got == 0 ? 9 : (uint32_t)got, 0, got == 0);
    }
    CHECK(longest == TURNS_FIRST_RUN && served[0] == 800 && served[1] == 100 && served[2] == 100);

    SECTION("alone, the composer's goes on; one that stopped asking or left holds nobody up");
    memset(&s, 0, sizeof(s));
    for (int k = 0; k < 20; k++) {
        c = turns_join(&s, 9, 0, true);
        CHECK(turns_start(&s, c, 0));
        turns_end(&s, c, 1);
    }
    CHECK(!s.passed);
    c = turns_join(&s, 9, 0, true);
    a = turns_join(&s, 1, 0, false);
    CHECK(!turns_start(&s, a, 0) && turns_start(&s, a, TURNS_STALE_US));
    turns_end(&s, a, 1);
    memset(&s, 0, sizeof(s));                               /* the role lost: its next batch waits like any */
    c = turns_join(&s, 9, 0, true);
    CHECK(turns_start(&s, c, 0));
    turns_end(&s, c, 1000);
    a = turns_join(&s, 1, 0, false);
    c = turns_join(&s, 9, 0, false);
    CHECK(turns_start(&s, a, 0));

    SECTION("a full queue still has the composer's place; hangs count against it as against all");
    memset(&s, 0, sizeof(s));
    for (int i = 0; i < TURNS_WAITERS; i++) CHECK(turns_join(&s, 7, 0, false) == i);
    CHECK(turns_join(&s, 8, 0, false) == -1 && turns_join(&s, 9, 0, true) == TURNS_WAITERS);
    CHECK(turns_start(&s, TURNS_WAITERS, 0));
}

static void test_hangs(void)
{
    SECTION("a program that keeps hanging is refused for a while, and only that one");
    memset(&s, 0, sizeof(s));
    for (int i = 0; i < TURNS_HANGS - 1; i++) turns_hung(&s, 1, 1000);
    CHECK(!turns_refused(&s, 1, 1000));
    turns_hung(&s, 1, 2000);
    CHECK(turns_refused(&s, 1, 2000) && !turns_refused(&s, 2, 2000));
    CHECK(turns_refused(&s, 1, 2000 + TURNS_HANG_US - 1) && !turns_refused(&s, 1, 2000 + TURNS_HANG_US));
    /* hangs far apart do not add up */
    for (int i = 0; i < 10; i++) turns_hung(&s, 2, i * TURNS_HANG_US);
    CHECK(!turns_refused(&s, 2, 10 * TURNS_HANG_US));
}

int main(void)
{
    test_memory();
    test_turns();
    test_composer();
    test_hangs();
    return test_end("turns_test");
}
