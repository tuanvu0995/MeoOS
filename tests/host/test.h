/* Minimal checks for the host-side tests: CHECK() counts and reports, test_end() gives the exit status */
#pragma once
#include <stdio.h>
static int test_checks, test_failures;
#define CHECK(cond) do { test_checks++; if (!(cond)) { test_failures++; \
    printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define SECTION(name) printf("- %s\n", name)
static inline int test_end(const char *name)
{
    printf("%s: %d checks, %d failed\n", name, test_checks, test_failures);
    return test_failures ? 1 : 0;
}
