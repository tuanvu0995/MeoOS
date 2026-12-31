/* "rng": state of the kernel random number generator and a quick statistical check of its output.
 * The check catches a broken generator (stuck, biased, repeating); it cannot prove that one is secure. */
#include "kernel.h"
#include "shell.h"

bool vrng_status(uint64_t *bytes);

#define SAMPLE (64 * 1024)

int cmd_rng(struct tty *t, int argc, char **argv)
{
    uint64_t vbytes, requests;
    uint32_t reseeds;
    uint8_t probe[32], prev[32];
    int have = random_get(probe, sizeof(probe));        /* also seeds the generator if it can be seeded */
    bool virtio = vrng_status(&vbytes);
    bool cpu = arch_entropy(prev, 8) > 0;
    random_stats(&reseeds, &requests);
    tprintf(t, "generator:  ChaCha20, fast key erasure, %s\n", random_seeded() ? "seeded" : "NOT SEEDED (no output)");
    tprintf(t, "virtio-rng: %s", virtio ? "present" : "absent");
    if (virtio) tprintf(t, ", %u bytes delivered", (unsigned)vbytes);
    tprintf(t, "\ncpu rng:    %s", cpu ? "present" : "absent");
    tprintf(t, "\nreseeds:    %u, requests: %u\n", (unsigned)reseeds, (unsigned)requests);
    if (have != 0) {
        tputs(t, "No hardware entropy source: start QEMU with -device virtio-rng-device (or -cpu max).\n");
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "test")) {
        static uint32_t hist[256];
        uint32_t ones = 0, repeats = 0;
        memset(hist, 0, sizeof(hist));
        memcpy(prev, probe, 32);
        for (int done = 0; done < SAMPLE; done += 32) {
            if (random_get(probe, 32) != 0) return 1;
            if (!memcmp(probe, prev, 32)) repeats++;
            memcpy(prev, probe, 32);
            for (int i = 0; i < 32; i++) {
                hist[probe[i]]++;
                ones += (uint32_t)__builtin_popcount(probe[i]);
            }
        }
        /* chi-square of the byte histogram against uniform: 255 degrees of freedom, mean 255, sd ~22.6 */
        uint64_t chi_x256 = 0;
        const uint32_t expect = SAMPLE / 256;
        for (int i = 0; i < 256; i++) {
            int64_t d = (int64_t)hist[i] - expect;
            chi_x256 += (uint64_t)(d * d);
        }
        uint32_t chi = (uint32_t)(chi_x256 / expect);
        uint32_t bits = SAMPLE * 8, ppm = (uint32_t)((uint64_t)ones * 1000000 / bits);
        bool ok = !repeats && chi > 150 && chi < 380 && ppm > 495000 && ppm < 505000;
        tprintf(t, "self test over %u bytes: ones %u.%03u%%, chi-square %u (expected about 255), repeated blocks %u: %s\n",
                (unsigned)SAMPLE, (unsigned)(ppm / 10000), (unsigned)(ppm % 10000 / 10), (unsigned)chi, (unsigned)repeats,
                ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
    tputs(t, "sample:     ");
    for (int i = 0; i < 16; i++) tprintf(t, "%02x", probe[i]);
    tputs(t, "\n");
    return 0;
}
