/* virtio-rng (virtio entropy device): the host's random numbers, one of the hardware entropy sources of the
 * kernel CSPRNG (lib/random.c). QEMU: -device virtio-rng-device. QEMU: virtio-rng-pci on a PC. hw_entropy() at the end of
 * this file combines it with the CPU's instruction; without the device vrng_read() returns 0 and nothing is
 * made up. */
#include "kernel.h"
#include "virtio.h"

#define RNG_BUF 64

static struct {
    bool probed, present;
    struct virtio_dev dev;
    struct virtq q;
    uint8_t *buf;
    uint64_t bytes;
} vr;

static bool vrng_probe(void)
{
    if (vr.probed) return vr.present;
    vr.probed = true;
    if (!virtio_find(V_ID_RNG, 0, &vr.dev)) return false;
    if (!virtio_begin(&vr.dev, 0, NULL) || !virtio_queue(&vr.q, &vr.dev, 0, 8)) return false;
    vr.buf = kmalloc_owner(RNG_BUF, OWNER_KERNEL);
    if (!vr.buf) return false;
    VQ_AVAIL_FLAGS(&vr.q) = 1;              /* polled: no interrupt wanted */
    virtio_ready(&vr.dev);
    vr.present = true;
    kprintf("[rng] virtio-rng entropy device\n");
    return true;
}

/* One request: the device fills up to RNG_BUF bytes. Polled; QEMU answers within microseconds. */
static size_t vrng_request(uint8_t *out, size_t n)
{
    if (!vrng_probe()) return 0;
    if (n > RNG_BUF) n = RNG_BUF;
    uint32_t len = 0;
    irq_state_t f = arch_irq_save();
    vr.q.desc[0] = (struct vq_desc){ virt_to_phys(vr.buf), (uint32_t)n, VD_WRITE, 0 };
    virtq_add(&vr.q, 0);
    virtq_kick(&vr.q);
    uint64_t t0 = platform_time_us();
    bool done;
    while (!(done = virtq_take(&vr.q, NULL, &len)))
        if (platform_time_us() - t0 > 200000) break;
    virtio_irq_ack(&vr.dev);
    if (!done) {
        /* The request is still queued and could complete into the buffer later: start over with a clean device */
        vr.present = false;
        arch_irq_restore(f);
        kprintf("[rng] virtio-rng does not answer, not using it any more\n");
        return 0;
    }
    if (len > n) len = (uint32_t)n;
    memcpy(out, vr.buf, len);
    memset(vr.buf, 0, RNG_BUF);
    vr.bytes += len;
    arch_irq_restore(f);
    return len;
}

/* Up to n bytes from the device; 0 if there is none (or it stopped answering) */
size_t vrng_read(void *buf, size_t n)
{
    uint8_t *p = buf;
    size_t have = 0;
    while (have < n) {
        size_t got = vrng_request(p + have, n - have);
        if (!got) break;
        have += got;
    }
    return have;
}

/* For the "rng" command: is the device there, and how much has it delivered */
bool vrng_status(uint64_t *bytes)
{
    if (bytes) *bytes = vr.bytes;
    return vrng_probe();
}

/* Every hardware source a virtual or real machine may have: virtio-rng and the CPU's random number
 * instruction (arch_entropy). Either one alone is enough; where both deliver, they are XORed. With neither
 * this returns 0 and the generator stays unseeded. A platform's platform_entropy() is normally this. */
size_t hw_entropy(void *buf, size_t n)
{
    uint8_t *p = buf, cpu[64];
    size_t have = vrng_read(buf, n);
    for (size_t i = 0; i < n; ) {
        size_t want = n - i < sizeof(cpu) ? n - i : sizeof(cpu), got = arch_entropy(cpu, want);
        if (!got) break;
        for (size_t k = 0; k < got; k++, i++) {
            if (i < have) p[i] ^= cpu[k];
            else { p[i] = cpu[k]; have = i + 1; }
        }
    }
    memset(cpu, 0, sizeof(cpu));
    return have;
}
