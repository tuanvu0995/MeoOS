/* Switching a PC off and resetting it through ACPI (docs/platforms/pc-boot.md, "Power off and restart"). The tables are
 * read at start, so that the log says what will work while it can still be written; registers are written only
 * by platform_poweroff() and platform_restart() (platform.c). What is written, and nothing else:
 *   power-off  SLP_TYP and SLP_EN of the PM1a and PM1b control registers, other bits as read; before that, only
 *              where the firmware left ACPI mode off: the FADT's ACPI_ENABLE value, once, to its SMI_CMD port
 *   reset      the value the FADT names into its reset register
 * Nothing is written at start: during normal use the machine stays as the firmware left it. */
#include "kernel.h"
#include "bootinfo.h"
#include "soc.h"
#include "acpi_tables.h"

#define PM1_SCI_EN   (1u << 0)
#define PM1_SLP_TYP  (7u << 10)
#define PM1_SLP_EN   (1u << 13)
#define ENABLE_WAIT_MS 3000     /* for SCI_EN after the request */

static struct acpi_power power = { .no_off = "no ACPI tables", .no_reset = "no ACPI tables" };
static volatile void *pm1a_mem, *pm1b_mem, *reset_mem;      /* registers in memory space, mapped at start */

static const void *map(void *ctx, uint64_t phys, size_t n) { return arch_map_io(phys, n, IO_CACHED); }

static volatile void *map_register(const struct acpi_reg *r, size_t n, const char **why)
{
    if (!r->addr || r->space != ACPI_SPACE_MEMORY) return NULL;
    volatile void *p = arch_map_io(r->addr, n, IO_UNCACHED);
    if (!p) *why = "a register cannot be mapped";
    return p;
}

static uint16_t pm1_read(const struct acpi_reg *r, volatile void *mem)
{
    return r->space == ACPI_SPACE_IO ? inw((uint16_t)r->addr) : *(volatile uint16_t *)mem;
}

static void pm1_write(const struct acpi_reg *r, volatile void *mem, uint16_t v)
{
    if (r->space == ACPI_SPACE_IO) outw((uint16_t)r->addr, v);
    else *(volatile uint16_t *)mem = v;
}

static const char *space(const struct acpi_reg *r) { return r->space == ACPI_SPACE_IO ? "port" : "address"; }

void acpi_power_init(void)
{
    if (!boot_info.rsdp) return;
    acpi_power_parse(boot_info.rsdp, map, NULL, &power);
    if (!power.no_off) {
        pm1a_mem = map_register(&power.pm1a, 2, &power.no_off);
        pm1b_mem = map_register(&power.pm1b, 2, &power.no_off);
    }
    if (!power.no_reset) reset_mem = map_register(&power.reset, 1, &power.no_reset);

    if (power.no_off) kprintf("[acpi] power off: not available, %s\n", power.no_off);
    else kprintf("[acpi] power off: PM1a %s 0x%llx, PM1b 0x%llx, S5 types %u %u, ACPI mode %s\n", space(&power.pm1a),
                 (unsigned long long)power.pm1a.addr, (unsigned long long)power.pm1b.addr, power.slp_typa,
                 power.slp_typb, pm1_read(&power.pm1a, pm1a_mem) & PM1_SCI_EN ? "on"
                 : power.smi_cmd ? "off (power off switches it on first)" : "OFF (power off will not work)");
    if (power.no_reset) kprintf("[acpi] reset register: none, %s\n", power.no_reset);
    else kprintf("[acpi] reset register: %s 0x%llx, value 0x%02x\n", space(&power.reset),
                 (unsigned long long)power.reset.addr, power.reset_value);
    acpi_battery_init(power.dsdt, power.dsdt_len);
    sensors_init(power.dsdt, power.dsdt_len);
}

uint8_t acpi_century_register(void) { return power.century_reg; }

/* The standard hand-over from the firmware: ask once through SMI_CMD, then wait, bounded, for SCI_EN */
static bool enable_acpi(void)
{
    if (!power.smi_cmd) return false;
    kprintf("[acpi] switching ACPI mode on: port 0x%x, value 0x%02x\n", power.smi_cmd, power.acpi_enable);
    outb(power.smi_cmd, power.acpi_enable);
    for (unsigned ms = 0; ms < ENABLE_WAIT_MS; ms++) {
        if (pm1_read(&power.pm1a, pm1a_mem) & PM1_SCI_EN) return true;
        platform_delay_us(1000);
    }
    return false;
}

/* Enter S5. Interrupts off, devices stopped, everything on disk. Returns only if the machine is still on. */
const char *acpi_power_off(void)
{
    if (power.no_off) return power.no_off;
    if (!(pm1_read(&power.pm1a, pm1a_mem) & PM1_SCI_EN) && !enable_acpi())
        return "the firmware did not switch ACPI mode on (SCI_EN is clear)";
    uint16_t a = pm1_read(&power.pm1a, pm1a_mem);
    uint16_t b = power.pm1b.addr ? pm1_read(&power.pm1b, pm1b_mem) : 0;
    a = (uint16_t)((a & ~(PM1_SLP_TYP | PM1_SLP_EN)) | power.slp_typa << 10);
    b = (uint16_t)((b & ~(PM1_SLP_TYP | PM1_SLP_EN)) | power.slp_typb << 10);
    /* the type first, then the same with the enable bit, as the ACPI specification's own code does */
    pm1_write(&power.pm1a, pm1a_mem, a);
    if (power.pm1b.addr) pm1_write(&power.pm1b, pm1b_mem, b);
    pm1_write(&power.pm1a, pm1a_mem, (uint16_t)(a | PM1_SLP_EN));
    if (power.pm1b.addr) pm1_write(&power.pm1b, pm1b_mem, (uint16_t)(b | PM1_SLP_EN));
    platform_delay_us(3000000);
    return "the machine stayed on after the ACPI power-off";
}

/* Reset through the FADT's register, if there is one. Returns if the machine is still on. */
void acpi_reset(void)
{
    if (power.no_reset) return;
    if (power.reset.space == ACPI_SPACE_IO) outb((uint16_t)power.reset.addr, power.reset_value);
    else *(volatile uint8_t *)reset_mem = power.reset_value;
    platform_delay_us(200000);
}
