/* Host test of kernel/driver_match.c: which driver modules are loaded for the devices of a machine */
#include <string.h>
#include "kmod.h"
#include "test.h"

#define PCI(v, d, c, s) { .bus = DEVICE_BUS_PCI, .vendor = v, .device = d, .class = c, .subclass = s }
static const struct driver_device nic[] = { PCI(0x8086, 0x10d3, 2, 0) }, gpu[] = { PCI(0x8086, 0x4c8a, 3, 0) },
    unknown_gpu[] = { PCI(0x8086, 0x9999, 3, 0) },
    both[] = { PCI(0x8086, 0x10d3, 2, 0), PCI(0x8086, 0x4c8a, 3, 0), PCI(0x1234, 0x5678, 4, 3) };
static const struct driver_device l_nic[] = { DEVICE_PCI(0x8086, 0x10d3), DEVICE_PCI(0x8086, 0x0d4f) },
    l_gpu[] = { DEVICE_PCI(0x8086, 0x4c8a) }, l_usb[] = { DEVICE_USB_CLASS(3, 1, 1) }, l_net[] = { DEVICE_VIRTIO(1) },
    l_display[] = { { DEVICE_BUS_PCI, DEVICE_CLASS | DEVICE_SUBCLASS, 0, 0, 3, 0, 0, 0 } },
    l_nic_gpu[] = { DEVICE_PCI(0x8086, 0x10d3), DEVICE_PCI(0x8086, 0x4c8a) },
    l_gpu_sound[] = { DEVICE_PCI(0x8086, 0x4c8a), DEVICE_PCI(0x1234, 0x5678) }, l_sound[] = { DEVICE_PCI(0x1234, 0x5678) };

#define N(a) (sizeof(a) / sizeof((a)[0]))
#define CAND(n, l, o, ...) { .name = n, .devices = (const uint8_t *)(l), .ndevices = N(l), .order = o, __VA_ARGS__ }
#define CHOOSE(c, have) drivers_choose(c, N(c), have, N(have))
static bool used(const struct driver_candidate *c) { return c->fits && !c->rival; }

int main(void)
{
    SECTION("exact ids, and an unknown device");
    struct driver_candidate a[] = { CAND("nic", l_nic, 20), CAND("gpu", l_gpu, 20), CAND("usb", l_usb, 10), CAND("vnet", l_net, 10) };
    CHOOSE(a, nic);
    CHECK(used(&a[0]) && !a[1].fits && used(&a[2]) && !a[3].fits);     /* USB devices may come later: always */
    CHOOSE(a, unknown_gpu);
    CHECK(!a[0].fits && !a[1].fits);
    CHOOSE(a, both);
    CHECK(used(&a[0]) && used(&a[1]) && !a[3].fits);
    drivers_choose(a, N(a), NULL, 0);
    CHECK(!a[0].fits && !a[1].fits && used(&a[2]));

    SECTION("virtio ids are not PCI ids");
    const struct driver_device net[] = { { .bus = DEVICE_BUS_VIRTIO, .device = 1 } }, pci1[] = { PCI(0, 1, 0, 0) };
    CHOOSE(a, net);
    CHECK(used(&a[3]) && !a[0].fits);
    CHOOSE(a, pci1);
    CHECK(!a[3].fits);

    SECTION("two for one device: exact before class");
    struct driver_candidate b[] = { CAND("any", l_display, 1), CAND("exact", l_gpu, 90) };
    CHOOSE(b, gpu);
    CHECK(used(&b[1]) && b[0].fits && b[0].rival && !strcmp(b[0].rival, "exact"));
    CHOOSE(b, unknown_gpu);
    CHECK(used(&b[0]) && !b[1].fits);

    SECTION("then the order, the image, the name; before all of them the kernel");
    struct driver_candidate c[] = { CAND("a", l_gpu, 30), CAND("b", l_gpu, 20) };
    CHOOSE(c, gpu);
    CHECK(!used(&c[0]) && used(&c[1]));
    struct driver_candidate d[] = { CAND("a", l_gpu, 20, .additional = true), CAND("b", l_gpu, 20) };
    CHOOSE(d, gpu);
    CHECK(!used(&d[0]) && used(&d[1]));
    struct driver_candidate e[] = { CAND("b", l_gpu, 20), CAND("a", l_gpu, 20) };
    CHOOSE(e, gpu);
    CHECK(!used(&e[0]) && used(&e[1]));
    struct driver_candidate f[] = { CAND("a", l_gpu, 1), CAND("linked", l_display, 90, .in_kernel = true) };
    CHOOSE(f, gpu);
    CHECK(!used(&f[0]) && used(&f[1]));

    SECTION("chains: a driver that lost everything keeps no other one out");
    struct driver_candidate g[] = { CAND("x", l_nic, 10), CAND("y", l_nic_gpu, 20), CAND("z", l_gpu, 30) };
    CHOOSE(g, both);
    CHECK(used(&g[0]) && !used(&g[1]) && used(&g[2]));
    struct driver_candidate i[] = { CAND("x", l_nic, 10), CAND("y", l_nic_gpu, 20), CAND("z", l_gpu_sound, 30), CAND("s", l_sound, 5) };
    CHOOSE(i, both);
    CHECK(used(&i[0]) && !used(&i[1]) && used(&i[3]) && !used(&i[2]));

    SECTION("never two for one device, and none out without a reason");
    static const struct { const struct driver_device *l; unsigned n; } lists[] = {
        { l_nic, N(l_nic) }, { l_gpu, N(l_gpu) }, { l_display, N(l_display) }, { l_nic_gpu, N(l_nic_gpu) },
        { l_gpu_sound, N(l_gpu_sound) }, { l_sound, N(l_sound) } };
    int bad = 0;
    for (unsigned k = 0; k < 6 * 6 * 6 * 6; k++) {
        struct driver_candidate q[4];
        static const char *const names[] = { "p", "q", "r", "s" };
        for (unsigned j = 0, v = k; j < 4; j++, v /= 6)
            q[j] = (struct driver_candidate){ .name = names[j], .devices = (const uint8_t *)lists[v % 6].l,
                                              .ndevices = lists[v % 6].n, .order = (k * 7 + j * 5) % 3 };
        CHOOSE(q, both);
        for (unsigned dev = 0; dev < N(both); dev++) {
            unsigned n = 0;
            for (unsigned j = 0; j < 4; j++)
                for (unsigned m = 0; m < q[j].ndevices && used(&q[j]); m++)
                    n += device_matches((const struct driver_device *)q[j].devices + m, &both[dev]);
            bad += n > 1;
        }
        for (unsigned j = 0; j < 4; j++) {
            if (!q[j].rival) continue;
            bool holds = false;
            for (unsigned w = 0; w < 4; w++) holds |= used(&q[w]) && !strcmp(q[w].name, q[j].rival);
            bad += !holds;
        }
    }
    CHECK(bad == 0);
    return test_end("driver_match");
}
