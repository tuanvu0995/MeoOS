/* The performance request of the PC (soc/qemu-pc/hwp.c): make -C tests/host */
#include "hwp.h"
#include "test.h"

static uint64_t caps(unsigned highest, unsigned guaranteed, unsigned efficient, unsigned lowest)
{
    return highest | guaranteed << 8 | efficient << 16 | (uint64_t)lowest << 24;
}

int main(void)
{
    SECTION("the whole range, the processor chooses");
    CHECK(hwp_request(caps(44, 26, 11, 8), true) == 0x80002c08ull);
    CHECK(hwp_request(caps(44, 26, 11, 8), false) == 0x2c08ull);
    CHECK(hwp_request(caps(26, 26, 26, 26), true) == 0x80001a1aull);
    CHECK(hwp_request(0xffffffff00000000ull | caps(255, 1, 1, 1), true) == 0x8000ff01ull);    /* reserved bits */

    SECTION("capabilities that cannot be right: no request");
    CHECK(hwp_request(0, true) == 0);
    CHECK(hwp_request(caps(0, 0, 0, 8), true) == 0);
    CHECK(hwp_request(caps(44, 26, 11, 0), true) == 0);
    CHECK(hwp_request(caps(8, 8, 8, 44), true) == 0);
    return test_end("hwp_test");
}
