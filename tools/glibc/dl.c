/* dlopen() of a library with thread-local storage, used from the first thread and from a second one. */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>

static long (*add)(long);

static void *other(void *arg)
{
    (void)arg;
    return (void *)add(1);
}

int main(void)
{
    void *h = dlopen("/lib/glibc-test-plugin.so", RTLD_NOW);
    if (!h || !(add = (long (*)(long))dlsym(h, "plugin_add"))) {
        printf("dl: %s\n", dlerror());
        return 1;
    }
    long here = add(2);
    pthread_t t;
    void *there = NULL;
    if (pthread_create(&t, NULL, other, NULL) || pthread_join(t, &there)) return 1;
    int ok = here == 42 && (long)there == 41 && add(0) == 42 && !dlclose(h);
    printf("dl: %s\n", ok ? "ok" : "FAILED");
    return !ok;
}
