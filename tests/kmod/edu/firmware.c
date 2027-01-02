/* A stand-in driver that needs a firmware file, for tools/firmware-test.py (docs/drivers/firmware.md): QEMU's "edu", which
 * starts only once /data/firmware/edu/edu.bin is installed. */
#include "driver.h"
#include "firmware.h"
#include "kernel.h"
#include "vfs.h"

enum { VENDOR = 0x1234, DEVICE = 0x11e8 };
static const struct driver_device devices[] = { DEVICE_PCI(VENDOR, DEVICE) };

static bool start(void)
{
    static const struct firmware_request want = { "edu", "Test device", "edu/edu.bin", false };
    uint8_t *data;
    size_t len;
    int e = firmware_load(&want, 64 * 1024, OWNER_KERNEL, &data, &len);
    if (e) {
        kprintf("[edu] no firmware (%d)\n", e);
        return false;
    }
    kprintf("[edu] firmware of %u bytes\n", (unsigned)len);
    kfree(data);
    return true;
}
DRIVER(edu, DRIVER_NET, 50, start, devices);
