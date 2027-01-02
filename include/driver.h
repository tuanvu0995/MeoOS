/* A device driver as the kernel starts it. The same source is linked into the kernel or built as a loadable module
 * (docs/drivers/driver-modules.md); DRIVER() is the only thing in it that depends on which.
 *
 *     static const struct driver_device devices[] = { DEVICE_VIRTIO(V_ID_SOUND) };
 *     static bool start(void) { ...find the device, register it with its layer... }
 *     DRIVER(vsnd, DRIVER_SOUND, 10, start, devices);
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum driver_kind {
    DRIVER_SOUND = 1,               /* audio/audio.c: the first one that finds its device */
    DRIVER_NET,                     /* net/net.c: every one (include/netdev.h) */
    DRIVER_INPUT,                   /* drivers/input.c: every one (drivers/vinput.h) */
    DRIVER_USB,                     /* drivers/usb/usb.c: every one; a driver for a class of USB devices (usb.h) */
    DRIVER_GPU,                     /* kernel/init.c: the first that starts (include/gpu.h, display.h) */
    DRIVER_KINDS
};
#define DRIVER_ORDERS 100           /* struct driver.order is below this */

/* ---- the devices a driver is for ----
 * A filter: a module is loaded only if one of its devices is in the machine. It gives no permission; the start
 * function still looks at the device and may refuse it. No pointers: the loader reads the list from the file. */
enum device_bus { DEVICE_BUS_PCI = 1, DEVICE_BUS_USB, DEVICE_BUS_VIRTIO, DEVICE_BUSES };
enum { DEVICE_VENDOR_ID = 1, DEVICE_DEVICE_ID = 2, DEVICE_CLASS = 4, DEVICE_SUBCLASS = 8, DEVICE_PROTOCOL = 16,
       DEVICE_FIELDS = 31 };        /* which fields count; the others are 0 */
struct driver_device {
    uint8_t  bus, fields;
    uint16_t vendor, device;        /* virtio: only the device, its virtio id */
    uint8_t  class, subclass;       /* USB: of an interface, not of the whole device */
    uint8_t  protocol;              /* PCI: the programming interface */
    uint8_t  zero;
};
_Static_assert(sizeof(struct driver_device) == 10, "in the files of driver modules");
#define DRIVER_DEVICES_MAX 64
#define DEVICE_PCI(vendor_, device_) \
    { DEVICE_BUS_PCI, DEVICE_VENDOR_ID | DEVICE_DEVICE_ID, vendor_, device_, 0, 0, 0, 0 }
#define DEVICE_USB_CLASS(class_, subclass_, protocol_) \
    { DEVICE_BUS_USB, DEVICE_CLASS | DEVICE_SUBCLASS | DEVICE_PROTOCOL, 0, 0, class_, subclass_, protocol_, 0 }
#define DEVICE_USB_VENDOR_CLASS(vendor_, class_, subclass_, protocol_) \
    { DEVICE_BUS_USB, DEVICE_VENDOR_ID | DEVICE_CLASS | DEVICE_SUBCLASS | DEVICE_PROTOCOL, vendor_, 0, \
      class_, subclass_, protocol_, 0 }
#define DEVICE_USB_PRODUCT(vendor_, product_) \
    { DEVICE_BUS_USB, DEVICE_VENDOR_ID | DEVICE_DEVICE_ID, vendor_, product_, 0, 0, 0, 0 }
#define DEVICE_VIRTIO(id) { DEVICE_BUS_VIRTIO, DEVICE_DEVICE_ID, 0, id, 0, 0, 0, 0 }

/* `have` is a device of the machine: the same record with its values, whatever its `fields` */
static inline bool device_matches(const struct driver_device *want, const struct driver_device *have)
{
    return want->bus == have->bus && want->fields &&
           (!(want->fields & DEVICE_VENDOR_ID) || want->vendor == have->vendor) &&
           (!(want->fields & DEVICE_DEVICE_ID) || want->device == have->device) &&
           (!(want->fields & DEVICE_CLASS) || want->class == have->class) &&
           (!(want->fields & DEVICE_SUBCLASS) || want->subclass == have->subclass) &&
           (!(want->fields & DEVICE_PROTOCOL) || want->protocol == have->protocol);
}

struct driver {
    const char *name;
    uint32_t    kind;               /* enum driver_kind: the layer that starts it */
    uint32_t    order;              /* within its kind, the lowest first */
    bool      (*start)(void);       /* called once, from a task. False: the machine has no such device */
    const struct driver_device *devices;
    uint32_t    ndevices;           /* 1 to DRIVER_DEVICES_MAX */
};

#ifdef C3_MODULE
/* the one driver of the module: tools/kmod.py looks for this name */
#define DRIVER(id, kind_, order_, fn, devices_) \
    const struct driver module_driver = { #id, kind_, order_, fn, devices_, \
        sizeof(devices_) / sizeof((devices_)[0]) }
#else
#define DRIVER(id, kind_, order_, fn, devices_) \
    static const struct driver driver_##id = { #id, kind_, order_, fn, devices_, \
        sizeof(devices_) / sizeof((devices_)[0]) }; \
    static const struct driver *const driver_ptr_##id __attribute__((used, section("drivers"))) = &driver_##id
#endif

/* The drivers linked into the kernel (soc/<soc>/link.ld), in no particular order */
extern const struct driver *const __start_drivers[], *const __stop_drivers[];

/* Start the drivers of this kind, linked in or loaded, until one finds its device. False: none did. */
bool drivers_start(uint32_t kind);
/* Start every driver of this kind that was not started yet, and say how many found their device. A layer calls it
 * when it is ready for its drivers; one that can be ready before the modules are loaded (USB, for a root disk
 * there) calls it again once they are (usb_init(), from the input layer), and takes the late ones then. */
unsigned drivers_start_all(uint32_t kind);

/* kernel/hardware.c: the PCI and virtio devices of this machine; and the text of /proc/hardware, a line per device */
#define HARDWARE_MAX       80
#define HARDWARE_PROC_SIZE (12 * 1024)
unsigned hardware_devices(struct driver_device *have, unsigned max);
int hardware_proc(char *b, int max);
/* The driver for this device, linked in or loaded, and what became of it; NULL: there is none */
const char *driver_of(const struct driver_device *have, const char **state);

/* From a layer that gives its drivers devices after their start function (USB): did the driver take the one it
 * wanted? An installed module that only refuses is not used at the next start. */
#ifdef CONFIG_MODULES
void driver_result(const char *name, bool ok);
#else
static inline void driver_result(const char *name, bool ok) { (void)name; (void)ok; }
#endif
