/* Decoding the PC's CMOS clock (soc/qemu-pc/cmos_time.c): make -C tests/host */
#include "cmos_time.h"
#include "test.h"

#define BCD24 CMOS_B_24H
#define BIN24 (CMOS_B_24H | CMOS_B_BINARY)

/* 2026-12-31 23:59:58 as a BCD, 24 hour clock holds it */
static const struct cmos_time base = { 0x58, 0x59, 0x23, 0x31, 0x12, 0x26, 0, BCD24 };

static bool is(struct cmos_time raw, int year, int month, int day, int hour, int minute, int second)
{
    struct datetime d;
    return cmos_time_decode(&raw, &d) && d.year == year && d.month == month && d.day == day &&
           d.hour == hour && d.minute == minute && d.second == second;
}

static bool refused(struct cmos_time raw)
{
    struct datetime d;
    return !cmos_time_decode(&raw, &d);
}

static struct cmos_time with_hour(uint8_t hour, uint8_t status_b)
{
    struct cmos_time t = base;
    t.hour = hour;
    t.status_b = status_b;
    return t;
}

int main(void)
{
    struct cmos_time t;
    SECTION("formats");
    CHECK(is(base, 2026, 12, 31, 23, 59, 58));
    t = (struct cmos_time){ 58, 59, 23, 31, 12, 26, 0, BIN24 };
    CHECK(is(t, 2026, 12, 31, 23, 59, 58));

    SECTION("12 hour clock");
    CHECK(is(with_hour(0x12, 0), 2026, 12, 31, 0, 59, 58));             /* 12 AM */
    CHECK(is(with_hour(0x01, 0), 2026, 12, 31, 1, 59, 58));
    CHECK(is(with_hour(0x92, 0), 2026, 12, 31, 12, 59, 58));            /* 12 PM */
    CHECK(is(with_hour(0x91, 0), 2026, 12, 31, 23, 59, 58));
    CHECK(refused(with_hour(0x00, 0)));
    CHECK(refused(with_hour(0x13, 0)));
    t = (struct cmos_time){ 58, 59, 0x80 | 11, 31, 12, 26, 0, CMOS_B_BINARY };
    CHECK(is(t, 2026, 12, 31, 23, 59, 58));

    SECTION("century register");
    t = base; t.century = 0x20;
    CHECK(is(t, 2026, 12, 31, 23, 59, 58));
    t.century = 0x19;
    CHECK(refused(t));
    t.century = 0xff;
    CHECK(refused(t));

    SECTION("a clock that cannot be right");
    t = base; t.year = 0x00; CHECK(refused(t));                         /* 2000: never set */
    t = base; t.year = 0x23; CHECK(refused(t));
    t = base; t.year = 0x24; CHECK(is(t, 2024, 12, 31, 23, 59, 58));
    t = base; t.year = 0x99; CHECK(is(t, 2099, 12, 31, 23, 59, 58));
    t = base; t.second = 0x60; CHECK(refused(t));
    t = base; t.minute = 0x5a; CHECK(refused(t));                       /* not BCD */
    t = base; t.hour = 0x24; CHECK(refused(t));
    t = base; t.day = 0; CHECK(refused(t));
    t = base; t.month = 0x13; CHECK(refused(t));
    t = (struct cmos_time){ 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };  /* no clock at all */
    CHECK(refused(t));
    return test_end("cmos_time_test");
}
