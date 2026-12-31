/* The bus of the boot disk from an EFI device path (arch/x86_64/bootpath.c): only a disk inside the machine may
 * ever be called internal, since the kernel then looks at it without waiting for a USB stick */
#include "bootpath.h"
#include "bootinfo.h"
#include "test.h"

#define PCI   1, 1, 6, 0, 0, 0x1d
#define HD    4, 1, 4, 0
#define END   0x7f, 0xff, 4, 0
#define NVME  3, 23, 4, 0
#define SATA  3, 18, 4, 0
#define USB   3, 5, 6, 0, 1, 0
#define SCSI  3, 2, 4, 0

#define BUS(...) ({ static const uint8_t p[] = { __VA_ARGS__ }; boot_path_bus(p, sizeof(p)); })

int main(void)
{
    SECTION("disks inside the machine");
    CHECK(BUS(PCI, NVME, HD, END) == BOOT_BUS_INTERNAL);
    CHECK(BUS(PCI, SATA, HD, END) == BOOT_BUS_INTERNAL);

    SECTION("everything else waits for USB as before");
    CHECK(BUS(PCI, USB, HD, END) == BOOT_BUS_UNKNOWN);
    CHECK(BUS(PCI, USB, USB, HD, END) == BOOT_BUS_UNKNOWN);    /* behind a hub */
    CHECK(BUS(PCI, USB, NVME, HD, END) == BOOT_BUS_UNKNOWN);   /* an NVMe disk in a USB case */
    CHECK(BUS(PCI, SATA, USB, HD, END) == BOOT_BUS_UNKNOWN);
    CHECK(BUS(PCI, 3, 15, 4, 0, HD, END) == BOOT_BUS_UNKNOWN);
    CHECK(BUS(PCI, 3, 16, 4, 0, HD, END) == BOOT_BUS_UNKNOWN);
    CHECK(BUS(PCI, SCSI, HD, END) == BOOT_BUS_UNKNOWN);
    CHECK(BUS(PCI, HD, END) == BOOT_BUS_UNKNOWN);

    SECTION("damaged paths");
    CHECK(BUS(PCI, NVME, HD) == BOOT_BUS_UNKNOWN);             /* no end node */
    CHECK(BUS(PCI, NVME, 4, 1, 0, 0, END) == BOOT_BUS_UNKNOWN);
    CHECK(BUS(NVME, 4, 1, 200, 0, END) == BOOT_BUS_UNKNOWN);   /* a node longer than what there is */
    CHECK(boot_path_bus(NULL, 64) == BOOT_BUS_UNKNOWN);
    return test_end("bootpath_test");
}
