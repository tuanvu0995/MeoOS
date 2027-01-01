/* Temperatures and fans of a MacBook, from its SMC (drivers/apple/smc.h; docs/pc-boot.md, "Temperatures and
 * fans"). The SMC is looked for only where the DSDT names it ("APP0001"), so no other machine's ports are touched.
 * A task reads the sensors that answered at start, every POLL_MS; /proc/sensors shows the last values. Nothing is
 * set: the machine keeps controlling its fans. */
#include "kernel.h"
#include "soc.h"
#include "acpi_ec.h"
#include "../../drivers/apple/smc.h"

#define POLL_MS  5000
#define FANS_MAX 2

/* Which key is which place differs between Mac models: every known one is asked at start and the first that
 * answers for a place is kept. */
static const struct { const char *key, *place; } candidates[] = {
    { "TC0P", "cpu" }, { "TC0E", "cpu" }, { "TC0F", "cpu" }, { "TC0D", "cpu" },
    { "TB0T", "battery" },
    { "Ts0P", "palm_rest" },
    { "TPCD", "chipset" },
    { "Tm0P", "memory" }, { "TM0P", "memory" },
    { "TW0P", "wifi" },
    { "Th1H", "heatsink" },
};
#define CANDIDATES (sizeof(candidates) / sizeof(candidates[0]))

static struct smc_io smc;
static bool found;

/* What /proc/sensors shows. Written by the task with interrupts off, which also keeps other cores out. */
struct readings {
    unsigned temps, fans;
    struct { uint8_t candidate; int celsius; } temp[CANDIDATES];
    struct { unsigned rpm, min, max; } fan[FANS_MAX];
};
static struct readings now;

static uint8_t port_in(void *ctx, uint16_t port) { return inb(port); }
static void port_out(void *ctx, uint16_t port, uint8_t v) { outb(port, v); }
static void wait(void *ctx, unsigned us) { platform_delay_us(us); }

static void probe(struct readings *r)
{
    for (unsigned i = 0; i < CANDIDATES; i++) {
        if (r->temps && !strcmp(candidates[r->temp[r->temps - 1].candidate].place, candidates[i].place)) continue;
        int c;
        if (!smc_temperature(&smc, candidates[i].key, &c)) continue;
        r->temp[r->temps].candidate = (uint8_t)i;
        r->temp[r->temps++].celsius = c;
    }
    unsigned fans = smc_fan_count(&smc);
    r->fans = fans < FANS_MAX ? fans : FANS_MAX;
    for (unsigned i = 0; i < r->fans; i++) {
        smc_fan_rpm(&smc, i, "Ac", &r->fan[i].rpm);
        smc_fan_rpm(&smc, i, "Mn", &r->fan[i].min);
        smc_fan_rpm(&smc, i, "Mx", &r->fan[i].max);
    }
}

/* What the SMC itself says about the battery, the charger and the lid, logged once as it comes: on a MacBook whose
 * SMBus does not answer these may serve instead (docs/pc-boot.md, "Temperatures and fans"). Names and lengths are
 * the ones SMC tools list; nothing reads the values yet. */
static void log_battery_keys(void)
{
    static const struct { const char *key; uint8_t n; } keys[] = {
        { "BNum", 1 }, { "BSIn", 1 }, { "BRSC", 2 }, { "B0AV", 2 }, { "B0AC", 2 }, { "B0RM", 2 }, { "B0FC", 2 },
        { "B0DC", 2 }, { "B0CT", 2 }, { "B0TE", 2 }, { "B0TF", 2 }, { "AC-W", 1 }, { "MSLD", 1 },
    };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        uint8_t v[2] = { 0 };
        if (!smc_read(&smc, keys[i].key, v, keys[i].n)) kprintf("[smc] key %s: none\n", keys[i].key);
        else if (keys[i].n == 1) kprintf("[smc] key %s: %02x\n", keys[i].key, v[0]);
        else kprintf("[smc] key %s: %02x %02x\n", keys[i].key, v[0], v[1]);
    }
}

static void publish(const struct readings *r)
{
    irq_state_t s = arch_irq_save();
    now = *r;
    arch_irq_restore(s);
}

static void poll_task(void *arg)
{
    struct readings r = { 0 };
    probe(&r);
    publish(&r);
    kprintf("[smc] %u temperature sensors, %u fans\n", r.temps, r.fans);
    for (unsigned i = 0; i < r.temps; i++)
        kprintf("[smc] %s (%s): %d C\n", candidates[r.temp[i].candidate].place, candidates[r.temp[i].candidate].key,
                r.temp[i].celsius);
    log_battery_keys();
    if (!r.temps && !r.fans) return;
    for (;;) {
        task_sleep(POLL_MS);
        /* a read that fails keeps the last value */
        for (unsigned i = 0; i < r.temps; i++) smc_temperature(&smc, candidates[r.temp[i].candidate].key, &r.temp[i].celsius);
        for (unsigned i = 0; i < r.fans; i++) smc_fan_rpm(&smc, i, "Ac", &r.fan[i].rpm);
        publish(&r);
    }
}

void sensors_init(const uint8_t *dsdt, uint32_t len)
{
    uint16_t base;
    if (!acpi_dsdt_io_port(dsdt, len, "APP0001", &base)) return;
    smc = (struct smc_io){ port_in, port_out, wait, NULL, base };
    found = true;
    kprintf("[smc] Apple SMC at port 0x%x\n", base);
}

void sensors_start(void)
{
    if (found && task_create("sensors", poll_task, NULL, 8192, 3, NULL) < 0) kprintf("[smc] no task for polling\n");
}

int platform_sensors_status(char *b, int max)
{
    irq_state_t s = arch_irq_save();
    struct readings r = now;
    arch_irq_restore(s);
    int n = 0;
    if (max > 0) b[0] = 0;
    for (unsigned i = 0; i < r.temps && n < max; i++)
        n += ksnprintf(b + n, (size_t)(max - n), "temp_%s=%d\n", candidates[r.temp[i].candidate].place, r.temp[i].celsius);
    for (unsigned i = 0; i < r.fans && n < max; i++)
        n += ksnprintf(b + n, (size_t)(max - n), "fan%u_rpm=%u\nfan%u_min_rpm=%u\nfan%u_max_rpm=%u\n", i + 1,
                       r.fan[i].rpm, i + 1, r.fan[i].min, i + 1, r.fan[i].max);
    return n < max ? n : max > 0 ? max - 1 : 0;
}
