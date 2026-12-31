/* Host test of gui/instances.c (run by tools/test-input.sh). */
#include "../gui/instances.h"
#include <stdio.h>
#include <string.h>

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failed++; } } while (0)

static int dead_pid;
static bool alive(int pid, uint32_t serial) { (void)serial; return pid != dead_pid; }

static int lost;
static char lost_arg[INST_ARG_MAX];
static void told(const struct inst *e) { lost++; strcpy(lost_arg, inst_oldest(e)); }

int main(void)
{
    static struct inst_table t;
    char out[INST_ARG_MAX], longest[INST_ARG_MAX + 1];

    struct inst *e = inst_add(&t, "editor", 1000, 0);
    CHECK(e && inst_starting(&t, "editor", 1000) == e);
    CHECK(!inst_starting(&t, "editor", 0));               /* another user has its own instance */
    CHECK(!inst_starting(&t, "explorer", 1000));
    inst_expire(&t, INST_START_MS, alive, told);
    CHECK(e->used);                                          /* not yet bound, still in time */
    inst_bind(e, 7, 3);
    CHECK(inst_by_task(&t, 7, 3) == e && !inst_by_task(&t, 7, 4));

    CHECK(inst_take(e, out, sizeof(out)) == 0);
    CHECK(!inst_queue(e, "a", "") && !inst_queue(e, "bb", "") && !inst_queue(e, "c", "") && !inst_queue(e, "d", ""));
    CHECK(inst_queue(e, "e", "") == -1);                         /* full: nothing is replaced */
    CHECK(inst_take(e, out, 2) == -1);                       /* too small: it stays */
    CHECK(inst_take(e, out, sizeof(out)) == 1 && !strcmp(out, "a"));
    CHECK(!inst_queue(e, "e", ""));
    const char *order[] = { "bb", "c", "d", "e" };
    for (int i = 0; i < 4; i++) CHECK(inst_take(e, out, sizeof(out)) > 0 && !strcmp(out, order[i]));
    memset(longest, 'x', INST_ARG_MAX);
    longest[INST_ARG_MAX] = 0;
    CHECK(inst_queue(e, longest, "") == -1);
    longest[INST_ARG_MAX - 2] = 0;                         /* with the NUL of an empty directory: the limit */
    CHECK(!inst_queue(e, longest, ""));

    while (inst_take(e, out, sizeof(out)) > 0) { }
    CHECK(!inst_queue(e, "rel.txt", "/home/a"));            /* the caller's directory travels with it */
    CHECK(inst_take(e, out, sizeof(out)) == 7 && !strcmp(out, "rel.txt") && !strcmp(out + 8, "/home/a"));
    CHECK(!inst_queue(e, "gone", ""));

    dead_pid = 7;                                            /* it ended: its files go with it */
    inst_expire(&t, 1, alive, told);
    CHECK(!inst_by_task(&t, 7, 3));
    CHECK(lost == 1 && !strcmp(lost_arg, "gone"));           /* and somebody is told */
    dead_pid = 0;

    e = inst_add(&t, "slow", 0, 100);
    inst_expire(&t, 100 + INST_START_MS + 1, alive, told);
    CHECK(!inst_starting(&t, "slow", 0));                    /* never made a window */

    e = inst_add(&t, "shown", 0, 100);
    inst_bind(e, 9, 1);
    e->windowed = true;
    CHECK(!inst_starting(&t, "shown", 0));
    CHECK(!inst_queue(e, "f", ""));
    inst_expire(&t, 100 + INST_START_MS * 2, alive, told);
    CHECK(inst_by_task(&t, 9, 1) == e);                      /* a file waits: kept, however long it runs */
    inst_take(e, out, sizeof(out));
    inst_expire(&t, 101, alive, told);
    CHECK(!inst_by_task(&t, 9, 1));

    CHECK(inst_first_word("'/a b/it'\\''s' x", out, sizeof(out)) == 9 && !strcmp(out, "/a b/it's"));
    CHECK(inst_first_word("  network now", out, sizeof(out)) == 7 && !strcmp(out, "network"));
    CHECK(inst_first_word("abcd", out, 4) == -1);
    CHECK(lost == 1);                                       /* an entry with nothing waiting is no loss */

    for (int i = 0; i < INST_SLOTS; i++) CHECK(inst_add(&t, "a", i, 0));
    CHECK(!inst_add(&t, "a", 99, 0));

    printf(failed ? "instances: %d FAILED\n" : "instances: all passed\n", failed);
    return failed != 0;
}
