/* The PC's hardware clock: the CMOS real-time clock behind ports 0x70 (register index) and 0x71 (data), read
 * only. See docs/system/time.md.
 *
 * What is written, and nothing else: the index of a register to be read into port 0x70, with bit 7 clear (NMI
 * stays enabled). Port 0x71 is never written, so nothing in the CMOS memory or the clock can change. */
#include "kernel.h"
#include "arch.h"
#include "rtc.h"
#include "soc.h"
#include "cmos_time.h"

#define CMOS_INDEX      0x70
#define CMOS_DATA       0x71
#define REG_SECOND      0x00
#define REG_MINUTE      0x02
#define REG_HOUR        0x04
#define REG_DAY         0x07
#define REG_MONTH       0x08
#define REG_YEAR        0x09
#define REG_STATUS_A    0x0a
#define REG_STATUS_B    0x0b
#define A_UPDATING      0x80            /* the time registers are about to change or are changing */

/* An update takes about 2 ms and one port read about a microsecond: this bounds the wait at some 10 ms, and
 * ends it on a machine without a clock, whose ports read 0xff */
#define UPDATE_WAIT     10000
#define READ_TRIES      5

static uint8_t cmos_read(uint8_t reg)
{
    irq_state_t f = arch_irq_save();    /* nothing may move the index between the two accesses */
    outb(CMOS_INDEX, reg & 0x7f);
    uint8_t v = inb(CMOS_DATA);
    arch_irq_restore(f);
    return v;
}

static bool read_once(struct cmos_time *t, uint8_t century_reg)
{
    unsigned n = 0;
    while (cmos_read(REG_STATUS_A) & A_UPDATING)
        if (++n == UPDATE_WAIT) return false;
    *t = (struct cmos_time){
        .second = cmos_read(REG_SECOND), .minute = cmos_read(REG_MINUTE), .hour = cmos_read(REG_HOUR),
        .day = cmos_read(REG_DAY), .month = cmos_read(REG_MONTH), .year = cmos_read(REG_YEAR),
        .century = century_reg ? cmos_read(century_reg) : 0, .status_b = cmos_read(REG_STATUS_B),
    };
    return true;
}

/* The clock is taken to hold UTC: nothing on this machine says otherwise. One that another system keeps in local
 * time is off by the zone until the time comes from the network (docs/system/time.md). */
int platform_rtc_read(uint64_t *unix_seconds)
{
    uint8_t century_reg = acpi_century_register();
    struct cmos_time a, b;
    bool same = false;
    if (!read_once(&a, century_reg)) return RTC_E_VALUE;
    for (int i = 0; i < READ_TRIES && !same; i++) {     /* until two reads agree: no update fell in between */
        if (!read_once(&b, century_reg)) return RTC_E_VALUE;
        same = !memcmp(&a, &b, sizeof(a));
        a = b;
    }
    struct datetime d;
    uint32_t t;
    if (!same || !cmos_time_decode(&a, &d) || !date_to_time(&d, &t)) return RTC_E_VALUE;
    *unix_seconds = t;
    return RTC_OK;
}

int platform_rtc_write(uint64_t unix_seconds)
{
    (void)unix_seconds;
    return RTC_E_DENIED;
}
