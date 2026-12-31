/* Host test of lib/driver_list.c with lists that tools/c3repo.py signed (tools/c3pkg/driver_list_test.py runs it):
 *     driver_list_test <drivers.list> <drivers.list.sig> <key hex> <next key hex or -> <min serial> <now>
 * prints the result, and for an accepted list its facts, drivers and devices. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver_list.h"
#include "repo_list.h"

static size_t slurp(const char *path, char *buf, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    size_t n = fread(buf, 1, max, f);
    fclose(f);
    return n;
}

static const uint8_t *key(const char *hex, uint8_t out[32])
{
    if (!strcmp(hex, "-")) return NULL;
    for (int i = 0; i < 32; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); out[i] = (uint8_t)v; }
    return out;
}

int main(int argc, char **argv)
{
    static char text[DRIVER_LIST_MAX + 1], sig[65];
    static struct driver_list_entry e;
    if (argc != 7) return 2;
    size_t n = slurp(argv[1], text, sizeof(text));
    if (slurp(argv[2], sig, sizeof(sig)) != 64) return 2;
    /* an exact allocation, so that the sanitiser sees a read past the end */
    char *exact = malloc(n ? n : 1);
    memcpy(exact, text, n);
    uint8_t a[32], b[32];
    struct driver_list l;
    int r = driver_list_check(exact, n, (uint8_t *)sig, key(argv[3], a), key(argv[4], b),
                              (uint32_t)strtoul(argv[5], NULL, 10), (uint32_t)strtoul(argv[6], NULL, 10), &l);
    printf("result %d %s\n", r, repo_strerror(r));
    if (r) { free(exact); return 0; }
    printf("list %u|%u|%u\n", l.serial, l.expires, l.ndrivers);
    for (uint32_t i = 0; i < l.ndrivers; i++) {
        if (driver_list_entry(exact, n, i, &e)) return 1;
        printf("driver %s %s %u %u %u %02x%02x %s|%s\n", e.name, e.version, e.vcode, e.arch, e.size, e.interface[0],
               e.interface[31], e.file, e.title);
        for (uint32_t k = 0; k < e.ndevices; k++) {
            const struct driver_list_device *d = &e.device[k];
            printf("device %u %u %04x:%04x %02x.%02x.%02x\n", d->bus, d->fields, d->vendor, d->device, d->class,
                   d->subclass, d->protocol);
        }
    }
    if (driver_list_entry(exact, n, l.ndrivers, &e) != REPO_E_FORMAT) return 1;
    free(exact);
    return 0;
}
