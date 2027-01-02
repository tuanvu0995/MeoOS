/* Hardware clock (real-time clock): the time that survives power-off. See docs/system/time.md.
 *
 * Portable code calls rtc_read() and rtc_write(). They sit on two platform hooks; a platform without a
 * clock provides neither and the weak defaults in kernel/rtc.c answer RTC_E_NONE. Times are seconds since
 * 1970-01-01 00:00:00 UTC.
 *
 * What a platform's hooks must guarantee:
 *  - UTC. A clock that the firmware keeps in local time must not be passed on as it is: convert it, or
 *    return RTC_E_VALUE on read and RTC_E_DENIED on write until somebody has said which it is.
 *  - A plausible value or an error: a clock that is stopped, mid-update or unreadable gives RTC_E_VALUE,
 *    never a guess. (rtc_read() also rejects a time before this system was built.)
 *  - platform_rtc_read() is called once at boot from kmain(), after platform_init() and before interrupts
 *    are enabled and any task runs: it must not sleep, wait for an interrupt or use the heap. Later calls
 *    come from tasks. Both hooks finish in well under a millisecond, or in a few milliseconds where the device
 *    is busy updating itself (the PC's CMOS clock).
 *  - platform_rtc_write() may refuse with RTC_E_DENIED, for ever or until configured. That is a normal
 *    answer, not a fault: callers do not log it as an error. */
#pragma once
#include <stdint.h>

#define RTC_OK          0
#define RTC_E_NONE     (-1)     /* this machine has no hardware clock */
#define RTC_E_VALUE    (-2)     /* the clock cannot be read, or holds a time that cannot be right */
#define RTC_E_DENIED   (-3)     /* writing is not permitted on this platform */

int  rtc_read(uint64_t *unix_seconds);      /* RTC_OK and a checked time, or RTC_E_* */
int  rtc_write(uint64_t unix_seconds);      /* RTC_OK or RTC_E_* */
void rtc_boot(void);                        /* kmain: set the system clock from the hardware clock if it has one */
void rtc_sync(uint64_t unix_seconds);       /* the system clock was set: bring the hardware clock along */

/* The platform hooks (soc/<soc>/). Optional: see above. */
int  platform_rtc_read(uint64_t *unix_seconds);
int  platform_rtc_write(uint64_t unix_seconds);
