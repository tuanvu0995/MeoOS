/* Host test of soc/qemu-pc/acpi_tables.c (tools/acpi-test.py): ACPI tables built here, then damaged one way at
 * a time. A damaged table must make the operation unavailable, never give another register or value. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "acpi_tables.h"

#define BASE 0x100000u
static uint8_t mem[0x4000];
enum { RSDP = 0x0, XSDT = 0x100, FADT = 0x200, DSDT = 0x400, SSDT = 0x600, MADT = 0x800 };
static int failures;

static const void *map(void *ctx, uint64_t pa, size_t n)
{
    return pa >= BASE && pa - BASE <= sizeof(mem) && n <= sizeof(mem) - (pa - BASE) ? mem + (pa - BASE) : NULL;
}

static void put32(unsigned at, uint32_t v) { memcpy(mem + at, &v, 4); }
static void put64(unsigned at, uint64_t v) { memcpy(mem + at, &v, 8); }

static void checksum(unsigned at, unsigned len, unsigned field)
{
    uint8_t s = 0;
    mem[at + field] = 0;
    for (unsigned i = 0; i < len; i++) s += mem[at + i];
    mem[at + field] = (uint8_t)-s;
}

static unsigned len_of(unsigned at) { uint32_t n; memcpy(&n, mem + at + 4, 4); return n; }
static void seal(unsigned at) { checksum(at, len_of(at), 9); }

static void header(unsigned at, const char *sig, uint32_t len)
{
    memcpy(mem + at, sig, 4);
    put32(at + 4, len);
    seal(at);
}

static void gas(unsigned at, int space, int bits, uint64_t addr)
{
    mem[at] = (uint8_t)space; mem[at + 1] = (uint8_t)bits; mem[at + 2] = 0; mem[at + 3] = 0;
    put64(at + 4, addr);
}

/* Name (\_S5, Package () { 5, 5, 0, 0 }) */
static const uint8_t s5[] = { 0x08, '\\', '_', 'S', '5', '_', 0x12, 0x08, 0x04, 0x0a, 0x05, 0x0a, 0x05, 0x00, 0x00 };

static void build(void)
{
    memset(mem, 0, sizeof(mem));
    memcpy(mem + RSDP, "RSD PTR ", 8);
    mem[RSDP + 15] = 2;
    put32(RSDP + 20, 36);
    put64(RSDP + 24, BASE + XSDT);
    checksum(RSDP, 20, 8);
    checksum(RSDP, 36, 32);
    put64(XSDT + 36, BASE + FADT);
    put64(XSDT + 44, BASE + SSDT);
    header(XSDT, "XSDT", 36 + 16);
    put32(FADT + 40, BASE + DSDT);
    put32(FADT + 64, 0x1804);
    mem[FADT + 89] = 2;
    put32(FADT + 112, 1u << 10);
    gas(FADT + 116, 1, 8, 0xcf9);
    mem[FADT + 128] = 0x0f;
    header(FADT, "FACP", 244);
    memcpy(mem + DSDT + 40, s5, sizeof(s5));
    header(DSDT, "DSDT", 80);
    header(SSDT, "SSDT", 40);
}

static struct acpi_power parse(void)
{
    struct acpi_power p;
    acpi_power_parse(BASE + RSDP, map, NULL, &p);
    return p;
}

static void expect(const char *what, bool off, bool reset)
{
    struct acpi_power p = parse();
    bool ok = !p.no_off == off && !p.no_reset == reset;
    if (ok && off) ok = p.pm1a.addr == 0x1804 && p.pm1a.space == ACPI_SPACE_IO && !p.pm1b.addr && p.slp_typa == 5 && p.slp_typb == 5;
    if (ok && reset) ok = p.reset.addr == 0xcf9 && p.reset_value == 0x0f;
    printf("%s %s (off: %s; reset: %s)\n", ok ? "PASS" : "FAIL", what, p.no_off ? p.no_off : "yes", p.no_reset ? p.no_reset : "yes");
    if (!ok) failures++;
}

/* A MADT with 'n' enabled processors (APIC IDs 0 to n - 1), one disabled and the first one again */
static void expect_cpus(unsigned n, unsigned listed, unsigned more)
{
    build();
    for (unsigned i = 0; i < n + 2; i++) {
        uint8_t *e = mem + MADT + 44 + 8 * i;
        e[0] = 0; e[1] = 8; e[2] = (uint8_t)i;
        e[3] = (uint8_t)(i <= n ? i : 0);
        e[4] = i != n;
    }
    header(MADT, "APIC", 44 + 8 * (n + 2));
    put64(XSDT + 44, BASE + MADT);
    seal(XSDT);
    struct acpi_cpus c;
    acpi_cpus_parse(BASE + RSDP, map, NULL, &c);
    bool ok = !c.why && c.n == listed && c.more == more && c.apic_id[listed - 1] == listed - 1;
    printf("%s %u processors (%u listed, %u more)\n", ok ? "PASS" : "FAIL", n, c.n, c.more);
    if (!ok) failures++;
}

int main(void)
{
    build(); expect("good tables", true, true);
    build(); mem[RSDP + 9]++; expect("RSDP checksum wrong", false, false);
    build(); mem[RSDP + 33]++; expect("extended RSDP checksum wrong", false, false);
    build(); mem[XSDT + 9]++; expect("XSDT checksum wrong", false, false);
    build(); put64(XSDT + 36, 0); seal(XSDT); expect("no FADT", false, false);
    build(); mem[FADT + 9]++; expect("FADT checksum wrong", false, false);
    build(); put32(FADT + 4, 0xffffffffu); expect("FADT length absurd", false, false);
    build(); header(FADT, "FACP", 80); expect("FADT too short", false, false);
    build(); mem[DSDT + 9]++; expect("DSDT checksum wrong", false, true);
    build(); put32(FADT + 40, 0x10); seal(FADT); expect("DSDT address outside memory", false, true);
    build(); memset(mem + DSDT + 40, 0, sizeof(s5)); seal(DSDT); expect("no _S5", false, true);
    build(); mem[DSDT + 49] = 0x70; seal(DSDT); expect("_S5 element is not a constant", false, true);
    build(); mem[DSDT + 50] = 9; seal(DSDT); expect("_S5 type out of range", false, true);
    build(); mem[DSDT + 47] = 0x3f; seal(DSDT); expect("_S5 package longer than the table", false, true);
    build(); mem[DSDT + 48] = 1; seal(DSDT); expect("_S5 package with one element", false, true);
    build(); memcpy(mem + SSDT + 36, s5, sizeof(s5)); mem[SSDT + 36 + 10] = 6; header(SSDT, "SSDT", 60);
    expect("two _S5 packages that differ", false, true);
    build(); put32(FADT + 64, 0); seal(FADT); expect("no PM1a register", false, true);
    build(); put32(FADT + 64, 0x12345); seal(FADT); expect("PM1a port out of range", false, true);
    build(); mem[FADT + 89] = 4; seal(FADT); expect("PM1 length is not 2", false, true);
    build(); gas(FADT + 172, 2, 16, 0x1804); seal(FADT); expect("extended PM1a in PCI space", false, true);
    build(); gas(FADT + 172, 1, 32, 0x1804); seal(FADT); expect("extended PM1a of 32 bits", false, true);
    build(); put32(FADT + 112, 1u << 10 | 1u << 20); seal(FADT); expect("hardware-reduced", false, true);
    build(); put32(FADT + 112, 0); seal(FADT); expect("reset register not supported", true, false);
    build(); gas(FADT + 116, 2, 8, 0xcf9); seal(FADT); expect("reset register in PCI space", true, false);
    build(); gas(FADT + 116, 1, 16, 0xcf9); seal(FADT); expect("reset register of 16 bits", true, false);
    struct { const char *what; uint8_t in, out; } century[] = {
        { "the FADT names no century register", 0, 0 }, { "century register 0x32", 0x32, 0x32 },
        { "century register on top of the clock's own", 0x0b, 0 }, { "century register out of range", 0x80, 0 } };
    for (unsigned i = 0; i < sizeof(century) / sizeof(century[0]); i++) {
        build(); mem[FADT + 108] = century[i].in; seal(FADT);
        bool ok = parse().century_reg == century[i].out;
        printf("%s %s\n", ok ? "PASS" : "FAIL", century[i].what);
        if (!ok) failures++;
    }
    expect_cpus(12, 12, 0);
    expect_cpus(ACPI_CPUS_MAX, ACPI_CPUS_MAX, 0);
    expect_cpus(ACPI_CPUS_MAX + 6, ACPI_CPUS_MAX, 6);
    struct { const char *what; uint32_t smi; uint8_t value; uint32_t flags; uint16_t port; } smi[] = {
        { "no SMI_CMD", 0, 2, 0, 0 }, { "SMI_CMD without ACPI_ENABLE", 0xb2, 0, 0, 0 },
        { "SMI_CMD 0xb2", 0xb2, 2, 0, 0xb2 }, { "SMI_CMD that is no port", 0x10000, 2, 0, 0 },
        { "SMI_CMD on a hardware-reduced machine", 0xb2, 2, 1u << 20, 0 } };
    for (unsigned i = 0; i < sizeof(smi) / sizeof(smi[0]); i++) {
        build(); put32(FADT + 48, smi[i].smi); mem[FADT + 52] = smi[i].value;
        put32(FADT + 112, 1u << 10 | smi[i].flags); seal(FADT);
        struct acpi_power p = parse();
        bool ok = p.smi_cmd == smi[i].port && p.acpi_enable == (smi[i].port ? smi[i].value : 0);
        printf("%s %s\n", ok ? "PASS" : "FAIL", smi[i].what);
        if (!ok) failures++;
    }
    printf("%d failure(s)\n", failures);
    return failures != 0;
}
