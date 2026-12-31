/* The drivers of a layer, in their order (include/driver.h) */
#include "kernel.h"
#include "driver.h"
#include "kmod.h"

/* What became of the drivers linked in, for /proc/hardware */
enum { NOT_STARTED, STARTED, REFUSED };
static uint8_t linked_state[32];

static bool start_linked(const struct driver *const *d)
{
    size_t i = (size_t)(d - __start_drivers);
    bool ok = (*d)->start();
    if (i < sizeof(linked_state)) linked_state[i] = ok ? STARTED : REFUSED;
    return ok;
}

const char *driver_of(const struct driver_device *have, const char **state)
{
    static const char *const text[] = { [NOT_STARTED] = "loaded", [STARTED] = "started", [REFUSED] = "failed" };
    for (const struct driver *const *d = __start_drivers; d < __stop_drivers; d++)
        for (uint32_t i = 0; i < (*d)->ndevices; i++) {
            size_t k = (size_t)(d - __start_drivers);
            if (!device_matches(&(*d)->devices[i], have)) continue;
            *state = text[k < sizeof(linked_state) ? linked_state[k] : NOT_STARTED];
            return (*d)->name;
        }
#ifdef CONFIG_MODULES
    return modules_driver_of(have, state);
#else
    return NULL;
#endif
}

bool drivers_start(uint32_t kind)
{
    for (uint32_t order = 0; order < DRIVER_ORDERS; order++) {
        for (const struct driver *const *d = __start_drivers; d < __stop_drivers; d++)
            if ((*d)->kind == kind && (*d)->order == order && start_linked(d)) return true;
#ifdef CONFIG_MODULES
        if (modules_start(kind, order, false)) return true;
#endif
    }
    return false;
}

static uint32_t linked_done;        /* a bit per kind: the drivers linked into the kernel were started */

unsigned drivers_start_all(uint32_t kind)
{
    unsigned n = 0;
    bool linked = !(__atomic_fetch_or(&linked_done, 1u << kind, __ATOMIC_ACQ_REL) & 1u << kind);
    for (uint32_t order = 0; order < DRIVER_ORDERS; order++) {
        for (const struct driver *const *d = __start_drivers; linked && d < __stop_drivers; d++)
            if ((*d)->kind == kind && (*d)->order == order && start_linked(d)) n++;
#ifdef CONFIG_MODULES
        n += modules_start(kind, order, true);
#endif
    }
    return n;
}
