/* Host test for the time zone reader (lib/tz.c). Run by tools/tz-test.py, which writes the table and a
 * file of expected results taken from Python's zoneinfo. Usage: test_tz <table> <vectors>
 *
 * Vector lines (fields separated by one space; city text after a tab):
 *   U zone utc year month day weekday hour minute second utoff dst abbr     UTC -> local
 *   L zone year month day hour minute second utc                            local -> UTC (utc -1: must fail)
 *   X name                                                                  name that must not be found
 *   K index zone<TAB>city;country                                           row of the city list
 *   S count query                                                           city search (Rust reader only)
 * Then every truncated table must be refused and damaged tables must never be read out of bounds (build
 * with -fsanitize=address,undefined to make that check mean something). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tz.h"

static long checks, fails;

static void fail(const char *line, const char *why)
{
    if (fails++ < 20) printf("FAIL (%s): %s", why, line);
}

static void check_line(const struct tz_table *t, char *line)
{
    char zone[64], abbr[16], text[128];
    unsigned utc;
    long long want;
    int y, mo, d, wd, h, mi, s, off, dst, n;
    struct tz_time lt;
    struct tz_city city;

    checks++;
    if (sscanf(line, "U %63s %u %d %d %d %d %d %d %d %d %d %15s", zone, &utc, &y, &mo, &d, &wd, &h, &mi, &s, &off,
               &dst, abbr) == 12) {
        int id = tz_find(t, zone);
        if (id < 0 || strcmp(tz_zone_name(t, id), zone) != 0) fail(line, "zone not found");
        else if (tz_utc_to_local(t, id, utc, &lt) != 0) fail(line, "conversion failed");
        else if (lt.year != y || lt.month != mo || lt.day != d || lt.weekday != wd || lt.hour != h ||
                 lt.minute != mi || lt.second != s || lt.utoff != off || lt.dst != dst || strcmp(lt.abbr, abbr) != 0)
            fail(line, "wrong local time");
    } else if (sscanf(line, "L %63s %d %d %d %d %d %d %lld", zone, &y, &mo, &d, &h, &mi, &s, &want) == 8) {
        uint32_t got = 0;
        memset(&lt, 0xff, sizeof lt);               /* the fields it must ignore hold rubbish */
        lt.year = (uint16_t)y;
        lt.month = (uint8_t)mo;
        lt.day = (uint8_t)d;
        lt.hour = (uint8_t)h;
        lt.minute = (uint8_t)mi;
        lt.second = (uint8_t)s;
        int r = tz_local_to_utc(t, tz_find(t, zone), &lt, &got);
        if (want < 0 ? r == 0 : (r != 0 || got != (uint32_t)want)) {
            printf("  got r=%d utc=%u\n", r, got);
            fail(line, "wrong UTC time");
        }
    } else if (sscanf(line, "X %63s", zone) == 1) {
        if (tz_find(t, zone) >= 0) fail(line, "found a name that is not in the table");
    } else if (sscanf(line, "K %d %63s\t%127[^\n]", &n, zone, text) == 3) {
        char have[160];
        if (tz_city(t, n, &city) != 0) {
            fail(line, "no such city");
            return;
        }
        snprintf(have, sizeof have, "%s;%s", city.name, city.country);
        if (strcmp(have, text) != 0 || strcmp(tz_zone_name(t, city.zone), zone) != 0) fail(line, "wrong city");
    } else if (line[0] != 'S') {
        fail(line, "unreadable vector");
    }
}

/* Every lookup on every zone and city; the results do not matter, only that nothing is read out of bounds. */
static void exercise(const struct tz_table *t)
{
    static const uint32_t when[] = { 0, 946684800u, 1500000000u, 1800000000u, 2240611200u, 0xffffffffu };
    struct tz_time lt;
    struct tz_city city;
    uint32_t utc;

    for (int z = -1; z <= tz_zone_count(t); z++) {
        const char *name = tz_zone_name(t, z);
        if (name) (void)tz_find(t, name);
        for (unsigned i = 0; i < sizeof when / sizeof when[0]; i++) {
            if (tz_utc_to_local(t, z, when[i], &lt) == 0 && lt.year >= 1970) (void)tz_local_to_utc(t, z, &lt, &utc);
        }
    }
    for (int i = -1; i <= tz_city_count(t); i++) {
        if (tz_city(t, i, &city) == 0) (void)(strlen(city.name) + strlen(city.country));
    }
    (void)strlen(tz_version(t));
}

int main(int argc, char **argv)
{
    static char line[512];
    struct tz_table t, bad;

    if (argc != 3) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f);
    rewind(f);
    uint8_t *data = malloc(len);
    if (!data || fread(data, 1, len, f) != len) return 2;
    fclose(f);
    if (tz_open(&t, data, len) != 0) {
        printf("FAIL: the table does not open\n");
        return 1;
    }

    f = fopen(argv[2], "r");
    if (!f) return 2;
    while (fgets(line, sizeof line, f)) check_line(&t, line);
    fclose(f);

    /* out-of-range arguments */
    struct tz_time lt = { .year = 2026, .month = 2, .day = 30 };
    uint32_t utc;
    checks += 4;
    if (tz_local_to_utc(&t, 0, &lt, &utc) == 0) fail("30 February\n", "accepted");
    if (tz_utc_to_local(&t, tz_zone_count(&t), 0, &lt) == 0) fail("zone = count\n", "accepted");
    if (tz_utc_to_local(&t, -1, 0, &lt) == 0) fail("zone = -1\n", "accepted");
    if (tz_find(&t, "") >= 0 || tz_find(&t, NULL) >= 0) fail("empty name\n", "found");

    /* every truncated table is refused: the copy is exactly as long as claimed, so a read past it is caught */
    for (size_t cut = 0; cut < len; cut += cut < 4096 ? 1 : 997) {
        uint8_t *copy = malloc(cut ? cut : 1);
        memcpy(copy, data, cut);
        checks++;
        if (tz_open(&bad, copy, cut) == 0) fail("truncated table\n", "opened");
        free(copy);
    }
    /* damaged tables: whatever opens must be safe to use */
    uint32_t seed = 12345;
    uint8_t *copy = malloc(len);
    for (int round = 0; round < 3000; round++) {
        memcpy(copy, data, len);
        for (int k = 0; k < 1 + round % 4; k++) {
            seed = seed * 1664525u + 1013904223u;
            size_t at = round % 3 ? (seed >> 8) % len : (seed >> 8) % 4096;     /* favour header and indexes */
            copy[at] ^= (uint8_t)(1u << (seed & 7)) | (uint8_t)(seed >> 24);
        }
        checks++;
        if (tz_open(&bad, copy, len) == 0) exercise(&bad);
    }
    free(copy);
    free(data);

    printf("%ld checks, %ld failed\n", checks, fails);
    return fails != 0;
}
