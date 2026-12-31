/* ARM PL031 real-time clock (drivers/pl031.c). base: the address of its registers. Results: RTC_* (rtc.h). */
#pragma once
#include <stdint.h>

int pl031_read(uintptr_t base, uint64_t *unix_seconds);
int pl031_write(uintptr_t base, uint64_t unix_seconds);
