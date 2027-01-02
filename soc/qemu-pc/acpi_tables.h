/* What switching a PC off and resetting it needs from the ACPI tables (acpi_tables.c). Pure parsing: no
 * register is touched and no AML is run, so the same code is tested on the development computer
 * (tools/acpi-test.py). */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define ACPI_SPACE_MEMORY 0
#define ACPI_SPACE_IO     1

struct acpi_reg {
    uint64_t addr;              /* 0: there is no such register */
    uint8_t  space;             /* ACPI_SPACE_* */
};

struct acpi_power {
    const char *no_off;         /* NULL: power-off is described; else why not */
    const char *no_reset;       /* NULL: the reset register is described; else why not */
    struct acpi_reg pm1a, pm1b; /* the PM1 control registers, 16 bits wide; pm1b may be absent */
    struct acpi_reg reset;      /* 8 bits wide */
    uint8_t slp_typa, slp_typb; /* what \_S5 says goes into them */
    uint8_t reset_value;
    uint16_t smi_cmd;           /* the port that switches ACPI mode on when 'acpi_enable' is written; 0: none */
    uint8_t acpi_enable;
    uint8_t century_reg;        /* the CMOS register with the century of the clock; 0: there is none */
    const uint8_t *dsdt;        /* the DSDT, mapped, if it is sound (acpi_ec_scan() reads it); NULL: none */
    uint32_t dsdt_len;
};

/* Make 'n' bytes of physical memory readable; NULL if that cannot be done */
typedef const void *(*acpi_map_fn)(void *ctx, uint64_t phys, size_t n);

/* The processors the MADT lists as enabled, by APIC ID, in its order. An ID listed twice counts once (in 'more'
 * only if its first entry is in the list). */
#define ACPI_CPUS_MAX 64
struct acpi_cpus {
    const char *why;            /* NULL: the list is there; else why not, and n is 0 */
    unsigned n;
    unsigned more;              /* further ones that did not fit */
    uint32_t apic_id[ACPI_CPUS_MAX];
};
void acpi_cpus_parse(uint64_t rsdp, acpi_map_fn map, void *ctx, struct acpi_cpus *out);

/* The first table with this signature whose length and checksum hold, mapped, *len its length. NULL with *why
 * NULL: the tables are sound and there is none; NULL with *why set: whether there is one cannot be told. */
const uint8_t *acpi_find_table(uint64_t rsdp, acpi_map_fn map, void *ctx, const char *signature, uint32_t *len,
                               const char **why);

void acpi_power_parse(uint64_t rsdp, acpi_map_fn map, void *ctx, struct acpi_power *out);
