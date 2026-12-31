/* Host test of lib/repo_list.c with lists that tools/c3repo.py signed (tools/c3pkg/repo_test.py runs it):
 *     repo_test <repo.list> <repo.list.sig> <pinned key hex or -> <next key hex or -> <min serial> <now>
 * prints the result, and for an accepted list its facts and packages. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    static char text[REPO_LIST_MAX + 1], sig[65];
    if (argc != 7) return 2;
    size_t n = slurp(argv[1], text, sizeof(text));
    if (slurp(argv[2], sig, sizeof(sig)) != 64) return 2;
    /* an exact allocation, so that the sanitiser sees a read past the end */
    char *exact = malloc(n ? n : 1);
    memcpy(exact, text, n);
    uint8_t a[32], b[32];
    struct repo_list l;
    int r = repo_list_check(exact, n, (uint8_t *)sig, key(argv[3], a), key(argv[4], b),
                            (uint32_t)strtoul(argv[5], NULL, 10), (uint32_t)strtoul(argv[6], NULL, 10), &l);
    printf("result %d %s\n", r, repo_strerror(r));
    if (r) { free(exact); return 0; }
    char fp[33];
    repo_key_fingerprint(l.key, fp);
    printf("list %s|%s|%u|%u|%u|%u|%s|%d\n", l.name, l.owner, l.serial, l.expires, l.nsigners, l.npackages, fp,
           repo_name_reserved(l.name));
    for (uint32_t i = 0; i < l.npackages; i++) {
        struct repo_package p;
        if (repo_list_package(exact, n, i, &p)) return 1;
        printf("package %s %s %u %u %u %u %s", p.id, p.version, p.abi, p.arch, p.size, p.installed, p.file);
        for (int k = 0; k < p.nneeds; k++) printf(" needs %s:%u", p.needs[k].id, p.needs[k].abi);
        printf("\n");
    }
    free(exact);
    return 0;
}
