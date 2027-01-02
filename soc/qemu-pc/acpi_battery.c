/* Battery, charger and lid of a laptop (docs/platforms/pc-boot.md, "Battery, charger and lid"). The DSDT is searched at
 * start (acpi_ec_scan()); a task then polls: every POLL_MS it takes the EC's pending events and reads the lid,
 * every BATTERY_MS (at once after an event) the battery and the charger. No interrupt (SCI) is used, nothing is
 * switched: on a closed lid the log gets a line and the desktop a notification, the machine goes on running.
 * What the EC is sent: read (0x80) and query (0x84); written (0x81) are only the SMBus controller's request
 * registers, to ask the battery and the charger for a word.
 * On a Mac the SMC gives the battery, AC and lid instead (sensors.c, acpi_battery_from_smc()). */
#include "kernel.h"
#include "bootinfo.h"
#include "notify.h"
#include "power.h"
#include "soc.h"
#include "acpi_tables.h"
#include "acpi_ec.h"

#define POLL_MS     2000
#define BATTERY_MS  30000
#define MISSES_MAX  5           /* rounds without an answer before the battery counts as gone */
#define NAME_MAX    32

static struct acpi_ec_info info;
static struct ec_io ec;
static bool polling;
static bool from_smc;           /* the SMC holds the battery: the SMBus is not asked */
static unsigned misses;         /* rounds in a row in which the battery did not answer */

/* What /proc/power shows. Written by the task with interrupts off, which also keeps other cores out. */
static struct {
    struct battery bat;
    int ac, lid;                /* 1, 0, -1: not known */
    uint32_t changes;           /* counts every change of the three, so a reader sees that something moved */
} now = { .ac = -1, .lid = -1 };

static uint8_t port_in(void *ctx, uint16_t port) { return inb(port); }
static void port_out(void *ctx, uint16_t port, uint8_t v) { outb(port, v); }

/* Short waits spin; the SMBus controller's millisecond steps let other tasks run */
static void wait(void *ctx, unsigned us)
{
    if (us >= 1000) task_sleep(us / 1000);
    else platform_delay_us(us);
}

static const void *map(void *ctx, uint64_t phys, size_t n) { return arch_map_io(phys, n, IO_CACHED); }

static const char *onoff(int v, const char *yes, const char *no) { return v < 0 ? "unknown" : v ? yes : no; }

static void log_battery(const char *how, const struct battery *b)
{
    const char *unit = b->mwh ? "mWh" : "mAh";
    int a = b->ma < 0 ? -b->ma : b->ma;
    kprintf("[battery] %s: %u%%, %s", how, b->percent, battery_state_name(b->state));
    if (b->minutes) kprintf(", %u:%02u left", b->minutes / 60, b->minutes % 60);
    kprintf(", %u.%03u V, %s%d.%03u A, %u/%u %s\n", b->mv / 1000, b->mv % 1000, b->ma < 0 ? "-" : "",
            a / 1000, a % 1000, (unsigned)b->now, (unsigned)b->full, unit);
}

/* The battery's maker and name, once, for reading the log later (SBS ManufacturerName 0x20, DeviceName 0x21) */
static void log_names(void)
{
    uint8_t maker[NAME_MAX + 1], name[NAME_MAX + 1];
    int m = smb_read_block(&ec, info.smb_base, SBS_BATTERY, 0x20, maker);
    int n = smb_read_block(&ec, info.smb_base, SBS_BATTERY, 0x21, name);
    maker[m > 0 ? m : 0] = 0;
    name[n > 0 ? n : 0] = 0;
    kprintf("[battery] SBS: %s %s, design %u %s, %u cycles\n", maker, name, (unsigned)now.bat.design,
            now.bat.mwh ? "mWh" : "mAh", now.bat.cycles);
}

static void set(int *field, int v)
{
    irq_state_t s = arch_irq_save();
    if (*field != v) { *field = v; now.changes++; }
    arch_irq_restore(s);
}

static void set_lid(int v)
{
    if (v < 0 || v == now.lid) return;
    bool first = now.lid < 0;
    set(&now.lid, v);
    kprintf("[lid] %s\n", v ? "open" : "closed");
    if (!v && !first) notify_system("Lid closed", "The computer keeps running");
}

static void read_lid(void)
{
    if (info.lid_field.name[0]) set_lid(ec_field_read(&ec, &info.lid_field));
}

static void set_ac(int ac)
{
    if (ac == now.ac) return;
    kprintf("[ac] %s\n", onoff(ac, "online", "offline"));
    set(&now.ac, ac);
}

/* What the charger says, checked against what the battery does (sbs_ac_decide()) */
static void read_ac(const struct battery *b)
{
    static bool told;
    uint16_t status = 0;
    int charger = info.sbs ? sbs_ac_online(&ec, info.smb_base, &status) : -1;
    int ac = sbs_ac_decide(charger, b);
    if (charger == 0 && ac == 1 && !told) {
        kprintf("[ac] the charger says offline (status 0x%04x), the battery is not discharging\n", status);
        told = true;
    }
    if (ac < 0 && info.ac_field.name[0]) ac = ec_field_read(&ec, &info.ac_field);
    if (!from_smc) set_ac(ac);
}

/* Why the battery did not answer, with the controller's registers as they are now */
static void log_fault(const struct smb_fault *f)
{
    uint8_t protocol = 0xff, status = 0xff;
    bool read = ec_read(&ec, (uint8_t)(info.smb_base + SMB_PRTCL), &protocol) &&
                ec_read(&ec, (uint8_t)(info.smb_base + SMB_STS), &status);
    kprintf("[battery] SBS: no answer (%s; device 0x%02x, command 0x%02x, status 0x%02x; now protocol 0x%02x, status "
            "0x%02x%s)\n", f->why ? f->why : "?", f->dev, f->cmd, f->status, protocol, status,
            read ? "" : ", the EC cannot be read");
}

/* The battery the screen and /proc/power show from now on */
static bool publish(const struct battery *b)
{
    bool moved = b->present != now.bat.present || b->state != now.bat.state || b->percent != now.bat.percent;
    irq_state_t s = arch_irq_save();
    now.bat = *b;
    if (moved) now.changes++;
    arch_irq_restore(s);
    return moved;
}

void acpi_battery_from_smc(const struct battery *b, int ac, int lid)
{
    from_smc = true;
    misses = 0;
    if (publish(b)) log_battery("SMC", b);
    set_ac(ac);
    if (!info.lid_field.name[0]) set_lid(lid);
}

static void read_power(bool all)
{
    if (from_smc) return;
    if (!info.sbs) {
        read_ac(NULL);
        return;
    }
    struct battery b = now.bat;
    all = all || !b.design;             /* not read yet */
    bool ok = sbs_battery_read(&ec, info.smb_base, &b, all);
    struct smb_fault f = smb_last_fault();     /* the battery's, before the charger is asked */
    read_ac(ok ? &b : NULL);
    if (from_smc) return;                       /* it answered while the SMBus was being asked */
    if (!ok) {
        static struct smb_fault said;
        if (!now.bat.present) {         /* never there, or given up: said once, and again when the reason changes */
            if (f.why != said.why || f.dev != said.dev || f.cmd != said.cmd || f.status != said.status) log_fault(&f);
            said = f;
            return;
        }
        /* one lost answer does not take the battery from the screen: the last values stay for a few rounds */
        log_fault(&f);
        said = f;
        if (++misses < MISSES_MAX) return;
    }
    misses = 0;
    bool moved = publish(&b);
    if (ok && (moved || all)) log_battery("SBS", &b);
    static bool named;
    if (ok && !named) {                 /* once, whenever it first answers */
        log_names();
        named = true;
    }
}

static void poll_task(void *arg)
{
    read_lid();
    read_power(true);
    uint32_t since = 0;
    bool query_failed = false;
    for (;;) {
        task_sleep(POLL_MS);
        since += POLL_MS;
        bool event = false;
        for (int i = 0, q; i < 16 && (q = ec_query(&ec)) != 0; i++) {   /* a bounded drain: -1 ends it too */
            if (q < 0) {
                if (!query_failed) kprintf("[ec] query: no answer\n");     /* once: it would come every poll */
                query_failed = true;
                break;
            }
            event = true;
        }
        read_lid();
        /* after a lost answer: again at the next poll */
        if (event || misses || since >= BATTERY_MS) { read_power(false); since = 0; }
    }
}

void acpi_battery_init(const uint8_t *dsdt, uint32_t len)
{
    acpi_ec_scan(dsdt, len, &info);
    if (!dsdt) return;
    if (info.why) {
        uint32_t ecdt_len;
        const char *why;
        const uint8_t *ecdt = boot_info.rsdp ? acpi_find_table(boot_info.rsdp, map, NULL, "ECDT", &ecdt_len, &why) : NULL;
        if (ecdt && acpi_ecdt_ports(ecdt, ecdt_len, &info.data_port, &info.cmd_port)) info.why = NULL;
    }
    if (info.why) {
        if (info.lid || info.ac || info.sbs_battery || info.cm_battery) kprintf("[ec] none: %s\n", info.why);
        return;
    }
    ec = (struct ec_io){ port_in, port_out, wait, NULL, info.data_port, info.cmd_port };
    kprintf("[ec] ports 0x%x/0x%x, SMBus %s 0x%02x, SBS battery %s, lid field %s, AC field %s\n", info.data_port,
            info.cmd_port, info.sbs ? "at" : "none,", info.smb_base, info.sbs_battery ? "yes" : "no",
            info.lid_field.name[0] ? info.lid_field.name : "none", info.ac_field.name[0] ? info.ac_field.name : "none");
    if (info.cm_battery) kprintf("[battery] PNP0C0A: its _BST needs AML, not read\n");
    if (info.lid && !info.lid_field.name[0]) {
        kprintf("[lid] _LID is more than Return (<EC field>), not read:");
        for (unsigned i = 0; i < info.lid_body_n; i++) kprintf(" %02x", info.lid_body[i]);
        kprintf("\n");
    }
    if (info.ac && !info.ac_field.name[0] && !info.sbs) {
        kprintf("[ac] _PSR is more than Return (<EC field>), not read:");
        for (unsigned i = 0; i < info.ac_body_n; i++) kprintf(" %02x", info.ac_body[i]);
        kprintf("\n");
    }
    polling = info.sbs || info.lid_field.name[0] || info.ac_field.name[0];
}

void acpi_battery_start(void)
{
    if (polling && task_create("power", poll_task, NULL, 8192, 3, NULL) < 0) kprintf("[ec] no task for polling\n");
}

bool platform_power_info(struct power_info *out)
{
    irq_state_t s = arch_irq_save();
    struct battery bat = now.bat;
    uint32_t changes = now.changes;
    arch_irq_restore(s);
    if (!bat.present) return false;
    uint32_t health = bat.design ? bat.full * 100 / bat.design : 0;
    *out = (struct power_info){ .percent = bat.percent, .state = bat.state,
                                .health = (uint8_t)(health > 100 ? 100 : health), .minutes = bat.minutes,
                                .cycles = bat.cycles, .changes = changes };
    return true;
}

int platform_power_status(char *b, int max)
{
    irq_state_t s = arch_irq_save();
    struct battery bat = now.bat;
    int ac = now.ac, lid = now.lid;
    uint32_t changes = now.changes;
    arch_irq_restore(s);
    int n = bat.present
        ? ksnprintf(b, (size_t)max, "battery=present\npercent=%u\nstate=%s\nminutes=%u\nvoltage_mv=%u\ncurrent_ma=%d\n"
                    "charge_now=%u\ncharge_full=%u\ncharge_design=%u\nunit=%s\ncycles=%u\ntemperature_c=%d\n", bat.percent,
                    battery_state_name(bat.state), bat.minutes, bat.mv, bat.ma, (unsigned)bat.now,
                    (unsigned)bat.full, (unsigned)bat.design, bat.mwh ? "mWh" : "mAh", bat.cycles, bat.celsius)
        : ksnprintf(b, (size_t)max, "battery=none\n");
    if (n < max)
        n += ksnprintf(b + n, (size_t)(max - n), "ac=%s\nlid=%s\nchanges=%u\n", onoff(ac, "online", "offline"),
                       onoff(lid, "open", "closed"), changes);
    return n < max ? n : max - 1;
}
