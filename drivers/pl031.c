/* ARM PL031 real-time clock (PrimeCell RTC): a 32-bit counter of seconds since 1970, UTC.
 * Transport: memory mapped, polled, no interrupt used. QEMU "virt" always has one; its start value is
 * the host's time, or what "-rtc base=..." says.
 *
 * The data register is read for the time; a write to the load register sets it. Both are single 32-bit
 * accesses, so there is nothing to wait for and the functions are safe before interrupts are on. */
#include "kernel.h"
#include "arch.h"
#include "rtc.h"
#include "pl031.h"

#define RTCDR       0x000       /* data: the counter (read only) */
#define RTCLR       0x008       /* load: a write sets the counter */
#define RTCCR       0x00c       /* control: bit 0 = counter running */
#define PERIPH_ID0  0xfe0       /* 0x31 */
#define PERIPH_ID1  0xfe4       /* low nibble 0, high nibble 1: part number 0x031 */

static bool present(uintptr_t base)
{
    return (mmio_read32(base + PERIPH_ID0) & 0xff) == 0x31 && (mmio_read32(base + PERIPH_ID1) & 0x0f) == 0x00;
}

int pl031_read(uintptr_t base, uint64_t *unix_seconds)
{
    if (!present(base)) return RTC_E_NONE;
    if (!(mmio_read32(base + RTCCR) & 1)) mmio_write32(base + RTCCR, 1);    /* a stopped counter is started */
    *unix_seconds = mmio_read32(base + RTCDR);
    return RTC_OK;
}

int pl031_write(uintptr_t base, uint64_t unix_seconds)
{
    if (!present(base)) return RTC_E_NONE;
    if (unix_seconds > 0xffffffffu) return RTC_E_VALUE;
    mmio_write32(base + RTCLR, (uint32_t)unix_seconds);
    return RTC_OK;
}
