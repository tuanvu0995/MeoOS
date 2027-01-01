/* drivers/apple/smc.c against a fake SMC that holds a few keys */
#include <string.h>
#include "test.h"
#include "smc.h"

#define BASE 0x300

static struct {
    uint8_t status, out;
    char key[5];
    unsigned nkey, at, len;
    const uint8_t *value;
    unsigned commands, other_commands, waited_us;
} f;

static const struct { const char *key; uint8_t v[2]; unsigned len; } keys[] = {
    { "FNum", { 1 }, 1 },
    { "F0Ac", { 0x14, 0x40 }, 2 },          /* fpe2: 1296 rpm */
    { "TC0P", { 52, 0x80 }, 2 },            /* sp78: 52.5 */
    { "TB0T", { 0xff, 0 }, 2 },             /* below zero: not a sensor's value */
};

static uint8_t fin(void *ctx, uint16_t port)
{
    if (port == BASE + 4) return f.status;
    uint8_t v = f.value && f.at < f.len ? f.value[f.at++] : 0;
    if (f.at >= f.len) f.status = 0;
    return v;
}

static void fout(void *ctx, uint16_t port, uint8_t v)
{
    if (port == BASE + 4) {
        f.commands++;
        if (v != 0x10) f.other_commands++;
        f.status = 0x0c;
        f.nkey = 0;
        f.value = NULL;
    } else if (f.nkey < 4) {
        f.key[f.nkey++] = (char)v;
        f.status = 0x04;
    } else {
        f.at = 0;
        f.len = 0;
        f.status = 0;
        for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++)
            if (!strcmp(keys[i].key, f.key)) {
                f.value = keys[i].v;
                f.len = v < keys[i].len ? v : keys[i].len;
                f.status = 0x05;
            }
    }
}

static void fwait(void *ctx, unsigned us) { f.waited_us += us; }

static const struct smc_io smc = { fin, fout, fwait, NULL, BASE };

int main(void)
{
    SECTION("fans and temperatures");
    CHECK(smc_fan_count(&smc) == 1);
    unsigned rpm;
    CHECK(smc_fan_rpm(&smc, 0, "Ac", &rpm) && rpm == 1296);
    int c;
    CHECK(smc_temperature(&smc, "TC0P", &c) && c == 52);
    CHECK(!smc_temperature(&smc, "TB0T", &c));

    SECTION("an absent key fails, bounded");
    memset(&f, 0, sizeof f);
    CHECK(!smc_temperature(&smc, "TXXX", &c));
    CHECK(f.commands == 3 && f.waited_us <= 3 * 10000);
    CHECK(!smc_fan_rpm(&smc, 10, "Ac", &rpm));

    SECTION("only the read command is sent");
    CHECK(f.other_commands == 0);
    return test_end("smc_test");
}
