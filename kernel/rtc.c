/* Hardware clock, portable part (include/rtc.h): plausibility check, setting the system clock at boot and
 * writing the time back after the system clock was set. The device itself is behind platform_rtc_read()
 * and platform_rtc_write(); the weak versions here are for platforms without a clock. */
#include "kernel.h"
#include "clock.h"
#include "rtc.h"

#define RTC_DRIFT_MAX 2         /* seconds the hardware clock may differ before it is written again */

__attribute__((weak)) int platform_rtc_read(uint64_t *unix_seconds)  { (void)unix_seconds; return RTC_E_NONE; }
__attribute__((weak)) int platform_rtc_write(uint64_t unix_seconds)  { (void)unix_seconds; return RTC_E_NONE; }

static bool booting;            /* rtc_boot() is setting the clock: nothing to write back */

/* Midnight UTC of the day before this system was built ("Dec 24 2026" from the compiler; the day before
 * because that date is local time). A hardware clock that says it is earlier than that is wrong. */
static uint32_t build_time(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec", date[] = __DATE__;
    struct datetime d = { 0 };
    uint32_t t = 0;
    for (int m = 0; m < 12; m++) if (!strncmp(date, months + 3 * m, 3)) d.month = (uint8_t)(m + 1);
    d.day = (uint8_t)((date[4] == ' ' ? 0 : date[4] - '0') * 10 + date[5] - '0');
    d.year = (uint16_t)((date[7] - '0') * 1000 + (date[8] - '0') * 100 + (date[9] - '0') * 10 + date[10] - '0');
    if (!date_to_time(&d, &t)) return TIME_MIN_SANE;
    return t - 86400;
}

int rtc_read(uint64_t *unix_seconds)
{
    int r = platform_rtc_read(unix_seconds);
    if (r != RTC_OK) return r;
    return *unix_seconds >= build_time() && *unix_seconds < TIME_MAX_SANE ? RTC_OK : RTC_E_VALUE;
}

int rtc_write(uint64_t unix_seconds)
{
    if (unix_seconds < TIME_MIN_SANE || unix_seconds >= TIME_MAX_SANE) return RTC_E_VALUE;
    return platform_rtc_write(unix_seconds);
}

void rtc_boot(void)
{
    char text[32];
    uint64_t now = 0;
    int r = rtc_read(&now);
    if (r == RTC_E_NONE) return;
    if (r != RTC_OK) { kprintf("[clock] the hardware clock holds no usable time\n"); return; }
    booting = true;
    time_set((uint32_t)now);
    booting = false;
    time_format(text, sizeof(text), (uint32_t)now, true);
    kprintf("[clock] time from the hardware clock: %s\n", text);
}

/* Called by time_set_us() for every new setting of the system clock (NTP, date -s, Settings). The hardware
 * clock is written only when it is off by more than RTC_DRIFT_MAX seconds, so a regular time sync does not
 * write it every few hours. "No clock" and "not permitted" are normal and say nothing. */
void rtc_sync(uint64_t unix_seconds)
{
    static bool complained;
    uint64_t have = 0;
    if (booting || unix_seconds < TIME_MIN_SANE) return;
    int r = platform_rtc_read(&have);
    if (r == RTC_E_NONE) return;
    uint64_t diff = have > unix_seconds ? have - unix_seconds : unix_seconds - have;
    if (r == RTC_OK && diff <= RTC_DRIFT_MAX) return;
    r = rtc_write(unix_seconds);
    if (r == RTC_OK) kprintf("[clock] hardware clock set (it was %s)\n", diff > 86400 ? "more than a day off" : "off");
    else if (r == RTC_E_VALUE && !complained) { complained = true; kprintf("[clock] the hardware clock cannot be set\n"); }
}
