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

/* The battery's keys, as a MacBookPro12,1 on its charger gave them; a test changes them */
static struct { const char *key; uint8_t v[2]; unsigned len; } bat[] = {
    { "BNum", { 1 }, 1 },             { "BSIn", { 0x42 }, 1 },          { "BRSC", { 0, 99 }, 2 },
    { "B0AV", { 0x2f, 0x6c }, 2 },    { "B0AC", { 0, 0 }, 2 },          { "B0RM", { 0x15, 0xda }, 2 },
    { "B0FC", { 0x15, 0xe0 }, 2 },    { "B0CT", { 0, 0x2f }, 2 },       { "B0TF", { 0xff, 0xff }, 2 },
    { "MSLD", { 0 }, 1 },
};

static void set(const char *key, uint8_t high, uint8_t low)
{
    for (unsigned i = 0; i < sizeof bat / sizeof bat[0]; i++)
        if (!strcmp(bat[i].key, key)) { bat[i].v[0] = high; bat[i].v[1] = low; }
}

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
        for (unsigned i = 0; i < sizeof bat / sizeof bat[0]; i++)
            if (!strcmp(bat[i].key, f.key)) {
                f.value = bat[i].v;
                f.len = v < bat[i].len ? v : bat[i].len;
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

    SECTION("the battery, on the charger and not charging");
    struct smc_battery b;
    CHECK(smc_has_battery(&smc) && smc_battery_read(&smc, &b));
    CHECK(b.percent == 99 && b.mv == 12140 && b.ma == 0 && b.now == 5594 && b.full == 5600 && b.cycles == 47);
    CHECK(b.ac == 1 && b.state == BAT_IDLE && b.minutes == 0);
    CHECK(smc_lid(&smc) == 1);

    SECTION("the battery, discharging without a time key, and charging");
    set("BSIn", 0x40, 0);
    set("B0AC", 0xfa, 0x24);                                            /* -1500 mA */
    CHECK(smc_battery_read(&smc, &b) && b.ac == 0 && b.state == BAT_DISCHARGING && b.ma == -1500 && b.minutes == 223);
    set("BSIn", 0x43, 0);
    set("B0AC", 0x03, 0xe8);
    set("B0TF", 0, 35);
    CHECK(smc_battery_read(&smc, &b) && b.ac == 1 && b.state == BAT_CHARGING && b.ma == 1000 && b.minutes == 35);
    set("MSLD", 1, 0);
    CHECK(smc_lid(&smc) == 0);

    SECTION("no battery");
    set("BNum", 0, 0);
    CHECK(!smc_has_battery(&smc) && !smc_battery_read(&smc, &b));

    SECTION("only the read command is sent");
    CHECK(f.other_commands == 0);
    return test_end("smc_test");
}
