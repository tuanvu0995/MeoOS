/* Which names a firmware file may have (lib/firmware_name.c) */
#include "test.h"
#include "firmware.h"
#include <string.h>


int main(void)
{
    SECTION("names that drivers use");
    CHECK(firmware_name_ok("brcm/brcmfmac43602-pcie.bin"));
    CHECK(firmware_name_ok("brcm/BCM20703A1-05ac-8290.hcd"));
    CHECK(firmware_name_ok("brcm/brcmfmac4356-pcie.Apple,MBP.txt"));
    CHECK(firmware_name_ok("facetimehd/firmware.bin"));
    CHECK(firmware_name_ok("a/b/c"));
    SECTION("names that would leave the folder or hide");
    CHECK(!firmware_name_ok(""));
    CHECK(!firmware_name_ok("/etc/passwd"));
    CHECK(!firmware_name_ok("../passwd"));
    CHECK(!firmware_name_ok("brcm/../../etc/passwd"));
    CHECK(!firmware_name_ok("brcm/.hidden"));
    CHECK(!firmware_name_ok("brcm//x"));
    CHECK(!firmware_name_ok("brcm/"));
    CHECK(!firmware_name_ok("a/b/c/d"));
    SECTION("other characters, unfinished files, length");
    CHECK(!firmware_name_ok("brcm/a b.bin"));
    CHECK(!firmware_name_ok("brcm/a\n.bin"));
    CHECK(!firmware_name_ok("brcm/x.bin.new"));
    char name[200];
    memset(name, 'a', sizeof(name));
    name[95] = 0;
    CHECK(firmware_name_ok(name));
    name[95] = 'a';
    name[96] = 0;
    CHECK(!firmware_name_ok(name));
    return test_end("firmware_name_test");
}
