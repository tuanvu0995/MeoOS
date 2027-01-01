/* The Apple System Management Controller (SMC, ACPI "APP0001"): the sensor and fan chip of a Mac. It holds values
 * under four-letter keys and is asked for them over I/O ports. Only its read command is ever sent: the fans stay
 * under the machine's own control. Pure logic over port callbacks, so a fake SMC tests it on the development
 * computer (tests/host/smc_test.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../../include/power.h"

struct smc_io {
    uint8_t (*in)(void *ctx, uint16_t port);
    void (*out)(void *ctx, uint16_t port, uint8_t v);
    void (*wait_us)(void *ctx, unsigned us);
    void *ctx;
    uint16_t base;              /* the data port; the command port is base + 4 */
};

#define SMC_VALUE_MAX 32

/* The first n bytes of a key's value. False: no such key, or the SMC did not answer. */
bool smc_read(const struct smc_io *smc, const char *key, uint8_t *v, unsigned n);
/* A temperature key (type "sp78": signed, 8 integer and 8 fraction bits) in whole degrees Celsius. False: no such
 * key, or a value no sensor gives (0 and below, above 127: an unfitted sensor reads so). */
bool smc_temperature(const struct smc_io *smc, const char *key, int *celsius);
/* The number of fans, 0 when the SMC does not say */
unsigned smc_fan_count(const struct smc_io *smc);
/* One value of a fan in rpm (type "fpe2": 14 integer and 2 fraction bits). what: "Ac" actual, "Mn" least, "Mx"
 * most. */
bool smc_fan_rpm(const struct smc_io *smc, unsigned fan, const char *what, unsigned *rpm);

/* The battery as a MacBook's SMC itself holds it (keys BNum, BSIn, BRSC, B0..). No design capacity is among them. */
struct smc_battery {
    uint8_t percent;
    uint8_t state;              /* BAT_* */
    int ac;                     /* on external power: 1, 0, or -1: not known */
    uint16_t mv;
    int16_t ma;                 /* < 0: out of the battery */
    uint16_t now, full;         /* mAh */
    uint16_t cycles;            /* 0: not known */
    uint16_t minutes;           /* to empty or to full; 0: not known */
};

/* True on a Mac that has a battery */
bool smc_has_battery(const struct smc_io *smc);
/* False: no battery, or a value the charge is made of was not answered; *b is then untouched */
bool smc_battery_read(const struct smc_io *smc, struct smc_battery *b);
/* The lid: 1 open, 0 closed, -1: the SMC does not say */
int smc_lid(const struct smc_io *smc);
