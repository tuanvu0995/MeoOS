/* A laptop's battery as the top bar shows it. The platform that has one provides it (soc/qemu-pc/acpi_battery.c);
 * everywhere else fs/proc.c answers that there is none. Programs read /proc/power instead. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { BAT_UNKNOWN, BAT_DISCHARGING, BAT_CHARGING, BAT_FULL, BAT_IDLE };

struct power_info {
    uint8_t percent;
    uint8_t state;              /* BAT_* */
    uint8_t health;             /* full charge now, in percent of the designed one; 0: not known */
    uint16_t minutes;           /* to empty or to full; 0: not known */
    uint16_t cycles;            /* 0: not known */
    uint32_t changes;           /* counts every change, so a reader sees that something moved */
};

/* False: there is no battery, or it has not answered */
bool platform_power_info(struct power_info *out);
