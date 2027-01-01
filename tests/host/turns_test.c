/* Host test of how much GPU memory each program has (drivers/intel/turns.c); whose turn it is: gpu_queue_test.c. */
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

int main(void)
{
    test_memory();
    return test_end("turns_test");
}
