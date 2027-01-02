/* The embedded controller of a laptop and what hangs on it: battery, charger, lid (docs/platforms/pc-boot.md, "Battery,
 * charger and lid"). No AML is run. acpi_ec_scan() finds by their bytes in the DSDT what Linux gets from the
 * namespace; the EC, its SMBus host controller and the Smart Battery are then talked to directly, as the ACPI and
 * Smart Battery specifications describe them. Pure logic over port callbacks, so a fake EC tests it on the
 * development computer (tests/host/acpi_ec_test.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "power.h"              /* BAT_* */

/* ---- what the DSDT says ---- */

/* A field of the EC's address space (OperationRegion of type EmbeddedControl) */
struct ec_field {
    char name[5];               /* "" : none */
    uint16_t bit;               /* from EC address 0 */
    uint8_t bits;
};

struct acpi_ec_info {
    const char *why;            /* NULL: there is an EC and its ports are known; else why not */
    uint16_t data_port, cmd_port;
    bool sbs;                   /* an SMBus host controller (ACPI0001) with its _EC: smb_base is where it sits */
    uint8_t smb_base;
    bool sbs_battery;           /* a Smart Battery System (ACPI0002) */
    bool cm_battery;            /* a control-method battery (PNP0C0A): its _BST is AML, not read here */
    bool lid, ac;               /* a lid (PNP0C0D), an AC adapter (ACPI0003) */
    struct ec_field lid_field;  /* the EC field that _LID returns, if that is all it does */
    struct ec_field ac_field;   /* the same for _PSR */
    uint8_t lid_body[16], ac_body[16];  /* the first bytes of _LID and _PSR where they were not understood */
    uint8_t lid_body_n, ac_body_n;
};

void acpi_ec_scan(const uint8_t *dsdt, uint32_t len, struct acpi_ec_info *out);
/* The first I/O port in the _CRS of the device whose _HID is id ("APP0001"). False: no such device or port. */
bool acpi_dsdt_io_port(const uint8_t *dsdt, uint32_t len, const char *id, uint16_t *port);
/* The ports of the ECDT, when the DSDT gives none. False: no usable ECDT. */
bool acpi_ecdt_ports(const uint8_t *ecdt, uint32_t len, uint16_t *data, uint16_t *cmd);

/* ---- talking to the EC ---- */

struct ec_io {
    uint8_t (*in)(void *ctx, uint16_t port);
    void (*out)(void *ctx, uint16_t port, uint8_t v);
    void (*wait_us)(void *ctx, unsigned us);
    void *ctx;
    uint16_t data, cmd;
};

bool ec_read(const struct ec_io *ec, uint8_t addr, uint8_t *v);
/* An event the EC has raised (SCI_EVT): its query number, 0 if there is none, -1 if the EC did not answer */
int  ec_query(const struct ec_io *ec);
/* One bit field of EC space, at most 8 bits inside one byte: -1 if it cannot be read */
int  ec_field_read(const struct ec_io *ec, const struct ec_field *f);

#define SMB_PRTCL   0           /* the host controller's registers, from its base: what runs, */
#define SMB_STS     1           /* and how it ended */

/* Why the last SMBus transfer that failed did so, for the log */
struct smb_fault {
    const char *why;            /* NULL: none failed yet */
    uint8_t dev, cmd;
    uint8_t status;             /* the controller's status register, or its protocol register where it is busy */
};
struct smb_fault smb_last_fault(void);

/* SMBus through the EC's host controller at 'base' (ACPI 6.x section 12.9). Device addresses are 7-bit. */
bool smb_read_word(const struct ec_io *ec, uint8_t base, uint8_t dev, uint8_t cmd, uint16_t *v);
/* A block of at most 32 bytes: its length, or -1 */
int  smb_read_block(const struct ec_io *ec, uint8_t base, uint8_t dev, uint8_t cmd, uint8_t *buf);

/* ---- the Smart Battery and its charger (Smart Battery Data Specification 1.1) ---- */

#define SBS_CHARGER 0x09
#define SBS_BATTERY 0x0b


struct battery {
    bool present;
    bool mwh;                   /* capacities in mWh, else mAh */
    uint8_t percent;
    uint8_t state;              /* BAT_* */
    uint16_t minutes;           /* to empty or to full; 0: not known */
    uint16_t mv;
    int16_t ma;                 /* < 0: out of the battery */
    uint32_t now, full, design;
    uint16_t cycles;
    int8_t celsius;             /* 0: not known */
};

/* Fill b from the battery at SBS_BATTERY. False: it did not answer (b->present false). design and cycles are
 * read only when all is true. */
bool sbs_battery_read(const struct ec_io *ec, uint8_t base, struct battery *b, bool all);
/* The charger's AC_PRESENT bit: 1, 0, or -1 when the charger does not answer; *status is its whole word */
int  sbs_ac_online(const struct ec_io *ec, uint8_t base, uint16_t *status);
/* Whether the machine is on external power: 1, 0, or -1. charger is what sbs_ac_online() gave; b the battery, or
 * NULL when it did not answer. A running laptop that takes nothing out of its battery is fed from outside, which a
 * MacBook's charger does not always say. */
int  sbs_ac_decide(int charger, const struct battery *b);
/* percent, state and minutes from the raw words; minutes is the time word that fits the state */
void sbs_battery_eval(struct battery *b, uint16_t status, uint16_t to_empty, uint16_t to_full);
const char *battery_state_name(uint8_t state);
