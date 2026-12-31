/* Kernel random number generator (CSPRNG).
 *
 * ChaCha20 with fast key erasure: every request runs the cipher once, the first 32 bytes of the key
 * stream replace the key and the rest is the output, so a later leak of the state does not reveal
 * earlier output. The key is derived (SHA-256) from hardware entropy that the platform supplies through
 * platform_entropy(); timer jitter is mixed in as an extra, uncredited input.
 *
 * Fail closed: until at least SEED_BYTES of hardware entropy have been absorbed, random_get() and
 * getrandom(GRND_NONBLOCK) return an error and random_bytes() waits. Nothing ever falls back to a
 * predictable generator here. */
#include "kernel.h"
#include "sha256.h"
#include "monocypher.h"

#define SEED_BYTES      32                      /* hardware entropy needed before any output */
#define RESEED_BYTES    (1u << 20)              /* fresh entropy after this much output ... */
#define RESEED_US       (300ull * 1000000)      /* ... or after this much time */
#define CHUNK           256                     /* output per cipher run (interrupts are off meanwhile) */

static uint8_t  key[32];
static bool     seeded;
static uint32_t credited;                       /* hardware entropy bytes absorbed before the first seed */
static uint32_t reseeds;
static uint64_t requests, out_since_reseed, last_reseed_us;

/* key = SHA-256(label || key || data || time || request counter) */
static void absorb(const void *data, size_t n)
{
    struct sha256 s;
    uint64_t extra[2] = { platform_time_us(), requests };
    sha256_init(&s);
    sha256_update(&s, "c3os-rng-v1", 11);
    sha256_update(&s, key, sizeof(key));
    sha256_update(&s, data, n);
    sha256_update(&s, extra, sizeof(extra));
    sha256_final(&s, key);
}

/* Ask the platform for hardware entropy and fold it into the key. True once the generator is seeded. */
static bool reseed(void)
{
    uint8_t fresh[SEED_BYTES];
    size_t got = platform_entropy(fresh, sizeof(fresh));
    if (got > sizeof(fresh)) got = sizeof(fresh);
    bool first = false;
    irq_state_t f = arch_irq_save();
    if (got) {
        absorb(fresh, got);
        reseeds++;
        out_since_reseed = 0;
        last_reseed_us = platform_time_us();
        if (!seeded) {
            credited += (uint32_t)got;
            if (credited >= SEED_BYTES) seeded = first = true;
        }
    }
    bool ok = seeded;
    arch_irq_restore(f);
    crypto_wipe(fresh, sizeof(fresh));
    if (first) kprintf("[rng] seeded with %u bytes of hardware entropy\n", (unsigned)credited);
    return ok;
}

bool random_seeded(void) { return seeded; }

void random_stats(uint32_t *reseed_count, uint64_t *request_count)
{
    if (reseed_count) *reseed_count = reseeds;
    if (request_count) *request_count = requests;
}

/* Mix caller-supplied data into the key. It never counts as entropy: it cannot seed the generator. */
void random_mix(const void *data, size_t n)
{
    irq_state_t f = arch_irq_save();
    absorb(data, n);
    arch_irq_restore(f);
}

int random_get(void *out, size_t n)
{
    uint8_t *p = out;
    if (!seeded) {
        if (!reseed()) return -1;
    } else if (out_since_reseed >= RESEED_BYTES || platform_time_us() - last_reseed_us >= RESEED_US) {
        if (!reseed()) last_reseed_us = platform_time_us();     /* source is gone for now: try again later */
    }
    while (n) {
        uint8_t block[32 + CHUNK], nonce[8];
        size_t take = n < CHUNK ? n : CHUNK;
        irq_state_t f = arch_irq_save();
        uint64_t nv = ++requests ^ (platform_time_us() << 24);  /* jitter; the key changes every run anyway */
        memcpy(nonce, &nv, sizeof(nonce));
        crypto_chacha20_djb(block, NULL, 32 + take, key, nonce, 0);
        memcpy(key, block, 32);
        out_since_reseed += take;
        arch_irq_restore(f);
        memcpy(p, block + 32, take);
        crypto_wipe(block, sizeof(block));
        p += take; n -= take;
    }
    return 0;
}

void random_bytes(void *out, size_t n)
{
    bool warned = false;
    while (random_get(out, n) != 0) {
        if (!warned) kprintf("[rng] no hardware entropy yet: a task that needs random numbers is waiting\n");
        warned = true;
        task_sleep(250);
    }
}

int getrandom(void *buf, size_t n, unsigned flags)
{
    if (n > 0x7fffffff) n = 0x7fffffff;
    if (flags & GRND_NONBLOCK) {
        if (random_get(buf, n) != 0) return -1;
    } else {
        random_bytes(buf, n);
    }
    return (int)n;
}
