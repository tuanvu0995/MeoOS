/* What a program is started with: the auxiliary vector, and a signal on an alternate stack of the size the kernel
 * asks for. (A program run by its path is sandboxed and may not start another one.) */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>

static volatile sig_atomic_t handled;
static volatile double in_handler;

static void handler(int sig)
{
    double local = sig * 1.5;
    in_handler = local * local;
    handled = 1;
}

static int failed(const char *what)
{
    printf("start: FAILED: %s\n", what);
    return 1;
}

int main(void)
{
    const char *platform = (const char *)getauxval(AT_PLATFORM);
    if (!platform || strcmp(platform, "x86_64")) return failed("AT_PLATFORM");
    if (!getauxval(AT_HWCAP) || getauxval(AT_SYSINFO_EHDR)) return failed("AT_HWCAP or AT_SYSINFO_EHDR");
    if (getauxval(AT_MINSIGSTKSZ) < 1024) return failed("AT_MINSIGSTKSZ");

    size_t size = getauxval(AT_MINSIGSTKSZ) + 4096;
    stack_t alt = { .ss_sp = malloc(size), .ss_size = size };
    struct sigaction act = { .sa_handler = handler, .sa_flags = SA_ONSTACK };
    volatile double kept = 1234.5;
    if (sigaltstack(&alt, NULL) || sigaction(SIGUSR1, &act, NULL) || raise(SIGUSR1)) return failed("signal setup");
    if (!handled || in_handler != (SIGUSR1 * 1.5) * (SIGUSR1 * 1.5) || kept != 1234.5) return failed("signal");

    puts("start: ok");
    return 0;
}
