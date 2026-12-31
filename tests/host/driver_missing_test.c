/* Host test of kernel/driver_missing.c: which devices get a notice, and what is remembered */
#include <stdio.h>
#include <string.h>
#include "driver_notice.h"
#include "test.h"

int main(void)
{
    struct missing_device d[MISSING_MAX];
    static char seen[NOTICED_SIZE];
    char id[MISSING_ID_MAX];

    SECTION("kinds and states");
    unsigned n = missing_devices(
        "pci 00:00.0 8086:29c0 06.00.00 - none\n"           /* a bridge */
        "pci 00:02.0 1002:73bf 03.00.00 - none\n"
        "pci 00:03.0 8086:10d3 02.00.00 e1000e started\n"
        "pci 00:04.0 8086:0d4f 02.00.00 e1000e failed\n"    /* has a driver */
        "pci 00:05.0 8086:0d50 02.00.00 other skipped\n"
        "pci 00:06.0 1002:73bf 03.00.00 - none\n"           /* the same model again */
        "usb 0-1 0bda:8153 02.06.00 - none\n"
        "usb 0-2 0bda:0001 03.01.01 - none\n"               /* a keyboard is no kind of ours */
        "virtio slot3 0000:0019 00.00.00 - none\n", d, MISSING_MAX);
    CHECK(n == 3);
    CHECK(!strcmp(d[0].id, "pci 1002:73bf") && !strcmp(d[0].kind, "Graphics card"));
    CHECK(!strcmp(d[1].id, "usb 0bda:8153") && !strcmp(d[1].kind, "Network adapter"));
    CHECK(!strcmp(d[2].id, "virtio 0000:0019") && !strcmp(d[2].kind, "Sound card"));

    SECTION("empty, short and cut lines");
    CHECK(missing_devices("", d, MISSING_MAX) == 0);
    CHECK(missing_devices("\n\npci\npci 00:02.0 1002:73bf\n", d, MISSING_MAX) == 0);
    CHECK(missing_devices("pci 00:02.0 1002:73bf 03.00.00 - none", d, MISSING_MAX) == 0);
    CHECK(missing_devices("pci 0 1:1 02.0 - none\npci 0 1:2 02.0 - none\n", d, 1) == 1);
    CHECK(missing_devices("pci 0 11111111111111111111111:1 02.0 - none\n", d, MISSING_MAX) == 0);

    SECTION("remembered ids");
    CHECK(!noticed_has(seen, "pci 1002:73bf"));
    noticed_add(seen, "pci 1002:73bf");
    CHECK(noticed_has(seen, "pci 1002:73bf") && !noticed_has(seen, "pci 1002:73b") && !noticed_has(seen, "1002:73bf"));
    for (int i = 0; i < NOTICED_MAX; i++) { snprintf(id, sizeof(id), "virtio 0000:%04x", i); noticed_add(seen, id); }
    CHECK(!noticed_has(seen, "pci 1002:73bf") && noticed_has(seen, "virtio 0000:0000") && noticed_has(seen, id));
    for (int i = 0; i < NOTICED_MAX; i++) { snprintf(id, sizeof(id), "abcdefghijklmnopqrs%04d", i); noticed_add(seen, id); }
    CHECK(strlen(seen) < NOTICED_SIZE && noticed_has(seen, id) && !noticed_has(seen, "virtio 0000:003f"));
    strcpy(seen, "no line end");
    noticed_add(seen, "pci 1:1");
    CHECK(!strcmp(seen, "pci 1:1\n"));
    return test_end("driver_missing_test");
}
