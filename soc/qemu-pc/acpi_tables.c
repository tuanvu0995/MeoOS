/* The parts of the ACPI tables that the list of processors (the MADT) and power-off and reset need: RSDP -> (X)SDT -> FADT, and the \_S5 package of
 * the DSDT and SSDTs. Everything is checked (signature, length, checksum, address space, width) and nothing is
 * guessed: what does not parse makes the operation unavailable. AML is not interpreted; a \_S5 package of
 * constants is recognised by its bytes. */
#include "acpi_tables.h"
#include <stdbool.h>

#define HEADER       36u
#define TABLE_MAX    (4u << 20)
#define ENTRIES_MAX  256u

#define FADT_DSDT        40
#define FADT_SMI_CMD     48
#define FADT_ACPI_ENABLE 52
#define FADT_PM1A_CNT    64
#define FADT_PM1B_CNT    68
#define FADT_PM1_CNT_LEN 89
#define FADT_CENTURY     108
#define FADT_FLAGS       112
#define FADT_RESET_REG   116
#define FADT_RESET_VALUE 128
#define FADT_X_DSDT      140
#define FADT_X_PM1A_CNT  172
#define FADT_X_PM1B_CNT  184
#define FADT_RESET_SUP   (1u << 10)
#define FADT_HW_REDUCED  (1u << 20)
#define GAS_SIZE         12

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static bool is(const uint8_t *p, const char *s, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (p[i] != (uint8_t)s[i]) return false;
    return true;
}

static bool sums(const uint8_t *p, uint32_t n)
{
    uint8_t s = 0;
    for (uint32_t i = 0; i < n; i++) s = (uint8_t)(s + p[i]);
    return s == 0;
}

/* A whole table: its own length, within bounds, and the checksum over it. NULL otherwise. */
static const uint8_t *table(uint64_t pa, acpi_map_fn map, void *ctx, uint32_t *len)
{
    const uint8_t *h = pa ? map(ctx, pa, HEADER) : NULL;
    if (!h) return NULL;
    uint32_t n = le32(h + 4);
    if (n < HEADER || n > TABLE_MAX) return NULL;
    const uint8_t *t = map(ctx, pa, n);
    if (!t || le32(t + 4) != n || !sums(t, n)) return NULL;
    *len = n;
    return t;
}

/* ---- \_S5 ---- */

/* One element of the package: a constant. False: something else, which is not guessed at. */
static bool constant(const uint8_t *p, uint32_t end, uint32_t *at, uint32_t *value)
{
    uint32_t i = *at, width;
    if (i >= end) return false;
    switch (p[i]) {
    case 0x00: case 0x01: *value = p[i]; *at = i + 1; return true;     /* ZeroOp, OneOp */
    case 0x0a: width = 1; break;                                        /* byte, word, double word */
    case 0x0b: width = 2; break;
    case 0x0c: width = 4; break;
    default: return false;
    }
    if (end - i - 1 < width) return false;
    *value = 0;
    for (uint32_t k = 0; k < width; k++) *value |= (uint32_t)p[i + 1 + k] << 8 * k;
    *at = i + 1 + width;
    return true;
}

/* The package after "_S5_": PackageOp PkgLength NumElements SLP_TYPa SLP_TYPb ... */
static bool s5_package(const uint8_t *p, uint32_t len, uint32_t at, uint32_t typ[2])
{
    if (len - at < 3 || p[at] != 0x12) return false;
    at++;
    uint32_t start = at, more = p[at] >> 6, size = more ? p[at] & 0x0f : p[at] & 0x3f;
    if (len - at < 1 + more) return false;
    for (uint32_t k = 0; k < more; k++) size |= (uint32_t)p[at + 1 + k] << (4 + 8 * k);
    at += 1 + more;
    if (size > len - start || start + size <= at) return false;
    uint32_t end = start + size;
    if (p[at++] < 2) return false;
    return constant(p, end, &at, &typ[0]) && constant(p, end, &at, &typ[1]) && typ[0] <= 7 && typ[1] <= 7;
}

struct s5 { bool found, bad; uint32_t typ[2]; };

/* Every "Name (_S5_, ...)" of one definition block. All of them must parse and agree. */
static void s5_scan(const uint8_t *t, uint32_t len, struct s5 *s)
{
    for (uint32_t i = HEADER; i + 4 <= len; i++) {
        if (!is(t + i, "_S5_", 4)) continue;
        bool name = (i > HEADER && t[i - 1] == 0x08) ||                         /* NameOp */
                    (i > HEADER + 1 && t[i - 1] == '\\' && t[i - 2] == 0x08);
        if (!name) continue;                                                    /* a reference */
        uint32_t typ[2];
        if (!s5_package(t, len, i + 4, typ) || (s->found && (typ[0] != s->typ[0] || typ[1] != s->typ[1]))) {
            s->bad = true;
            return;
        }
        s->found = true;
        s->typ[0] = typ[0];
        s->typ[1] = typ[1];
    }
}

/* ---- registers ---- */

/* A generic address structure of 'bits' bits, in I/O or memory space. False: present but not usable. */
static bool gas(const uint8_t *g, unsigned bits, struct acpi_reg *r)
{
    r->space = g[0];
    r->addr = le64(g + 4);
    if (!r->addr) return true;
    if (g[1] != bits || g[2] != 0) return false;
    if (r->space == ACPI_SPACE_IO) return r->addr <= 0x10000 - bits / 8;
    return r->space == ACPI_SPACE_MEMORY && !(r->addr & (bits / 8 - 1));
}

/* A PM1 control register: the extended field where the table has one, else the old I/O port */
static bool pm1(const uint8_t *f, uint32_t len, unsigned xoff, unsigned off, struct acpi_reg *r)
{
    if (len >= xoff + GAS_SIZE && le64(f + xoff + 4)) return gas(f + xoff, 16, r);
    r->space = ACPI_SPACE_IO;
    r->addr = le32(f + off);
    return r->addr <= 0xfffe;
}

static void fadt(const uint8_t *f, uint32_t len, struct acpi_power *out, uint64_t *dsdt)
{
    if (len <= FADT_PM1_CNT_LEN) { out->no_off = out->no_reset = "the FADT is too short"; return; }
    *dsdt = len >= FADT_X_DSDT + 8 && le64(f + FADT_X_DSDT) ? le64(f + FADT_X_DSDT) : le32(f + FADT_DSDT);
    uint32_t flags = len >= FADT_FLAGS + 4 ? le32(f + FADT_FLAGS) : 0;
    /* only a register of the CMOS memory, behind the clock's own: nothing else is read on the FADT's word */
    if (len > FADT_CENTURY && f[FADT_CENTURY] >= 0x0e && f[FADT_CENTURY] < 0x80) out->century_reg = f[FADT_CENTURY];

    /* both or neither, and a port: a machine that is in ACPI mode already needs neither */
    uint32_t smi = le32(f + FADT_SMI_CMD);
    if (!(flags & FADT_HW_REDUCED) && smi && smi <= 0xffff && f[FADT_ACPI_ENABLE]) {
        out->smi_cmd = (uint16_t)smi;
        out->acpi_enable = f[FADT_ACPI_ENABLE];
    }

    if (flags & FADT_HW_REDUCED) out->no_off = "a hardware-reduced ACPI machine has no PM1 registers";
    else if (f[FADT_PM1_CNT_LEN] != 2) out->no_off = "the PM1 control registers are not 16 bits wide";
    else if (!pm1(f, len, FADT_X_PM1A_CNT, FADT_PM1A_CNT, &out->pm1a) || !out->pm1a.addr ||
             !pm1(f, len, FADT_X_PM1B_CNT, FADT_PM1B_CNT, &out->pm1b))
        out->no_off = "the PM1 control registers are not usable";

    if (len <= FADT_RESET_VALUE || !(flags & FADT_RESET_SUP)) out->no_reset = "the FADT describes no reset register";
    else if (!gas(f + FADT_RESET_REG, 8, &out->reset) || !out->reset.addr)
        out->no_reset = "the reset register is not a byte in I/O or memory space";
    else out->reset_value = f[FADT_RESET_VALUE];
}

/* RSDP -> RSDT or XSDT: its bytes, the number of entries and their size. NULL: why is set. */
static const uint8_t *root_table(uint64_t rsdp_pa, acpi_map_fn map, void *ctx, uint32_t *count, unsigned *entry,
                                 const char **why)
{
    const uint8_t *rsdp = rsdp_pa ? map(ctx, rsdp_pa, 20) : NULL;
    if (!rsdp || !is(rsdp, "RSD PTR ", 8) || !sums(rsdp, 20)) { *why = "no valid RSDP"; return NULL; }
    uint64_t root_pa = le32(rsdp + 16);
    *entry = 4;
    if (rsdp[15] >= 2) {
        rsdp = map(ctx, rsdp_pa, HEADER);
        uint32_t n = rsdp ? le32(rsdp + 20) : 0;
        if (n != HEADER || !sums(rsdp, n)) { *why = "the extended RSDP has a wrong checksum"; return NULL; }
        if (le64(rsdp + 24)) { root_pa = le64(rsdp + 24); *entry = 8; }
    }
    uint32_t len;
    const uint8_t *root = table(root_pa, map, ctx, &len);
    if (!root || !is(root, *entry == 8 ? "XSDT" : "RSDT", 4)) { *why = "no valid RSDT or XSDT"; return NULL; }
    *count = (len - HEADER) / *entry;
    if (*count > ENTRIES_MAX) *count = ENTRIES_MAX;
    return root;
}

const uint8_t *acpi_find_table(uint64_t rsdp_pa, acpi_map_fn map, void *ctx, const char *signature, uint32_t *len,
                               const char **why)
{
    uint32_t count;
    unsigned entry;
    *why = 0;
    const uint8_t *root = root_table(rsdp_pa, map, ctx, &count, &entry, why);
    if (!root) return NULL;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = root + HEADER + i * entry;
        uint64_t pa = entry == 8 ? le64(e) : le32(e);
        const uint8_t *h = pa ? map(ctx, pa, HEADER) : NULL;
        if (!h) { *why = "an ACPI table cannot be read"; continue; }
        if (!is(h, signature, 4)) continue;
        const uint8_t *t = table(pa, map, ctx, len);
        *why = t ? 0 : "that ACPI table is damaged";
        return t;
    }
    return NULL;
}

/* ---- MADT: the processors ---- */

#define MADT_ENTRIES      44        /* after the header: the local APIC's address and the flags */
#define MADT_LAPIC        0
#define MADT_X2APIC       9
#define MADT_ENABLED      1u

static void madt_add(struct acpi_cpus *out, uint32_t id)
{
    for (unsigned i = 0; i < out->n; i++)
        if (out->apic_id[i] == id) return;
    if (out->n < ACPI_CPUS_MAX) out->apic_id[out->n++] = id;
    else out->more++;
}

void acpi_cpus_parse(uint64_t rsdp_pa, acpi_map_fn map, void *ctx, struct acpi_cpus *out)
{
    *out = (struct acpi_cpus){ 0 };
    uint32_t count, len = 0;
    unsigned entry;
    const uint8_t *root = root_table(rsdp_pa, map, ctx, &count, &entry, &out->why), *t = NULL;
    if (!root) return;
    for (uint32_t i = 0; i < count && !t; i++) {
        const uint8_t *e = root + HEADER + i * entry;
        t = table(entry == 8 ? le64(e) : le32(e), map, ctx, &len);
        if (t && !is(t, "APIC", 4)) t = NULL;
    }
    if (!t || len < MADT_ENTRIES) { out->why = "no valid MADT"; return; }
    for (uint32_t at = MADT_ENTRIES; at + 2 <= len; ) {
        const uint8_t *m = t + at;
        uint32_t size = m[1];
        if (size < 2 || size > len - at) { out->why = "a MADT entry has a wrong length"; out->n = out->more = 0; return; }
        if (m[0] == MADT_LAPIC && size >= 8 && (le32(m + 4) & MADT_ENABLED) && m[3] != 0xff) madt_add(out, m[3]);
        if (m[0] == MADT_X2APIC && size >= 16 && (le32(m + 8) & MADT_ENABLED) && le32(m + 4) != 0xffffffffu)
            madt_add(out, le32(m + 4));
        at += size;
    }
    if (!out->n) out->why = "the MADT lists no enabled processor";
}

void acpi_power_parse(uint64_t rsdp_pa, acpi_map_fn map, void *ctx, struct acpi_power *out)
{
    *out = (struct acpi_power){ 0 };
#define GIVE_UP(why) do { out->no_off = out->no_reset = (why); return; } while (0)
    uint32_t count, len;
    unsigned entry;
    const char *why = NULL;
    const uint8_t *root = root_table(rsdp_pa, map, ctx, &count, &entry, &why);
    if (!root) GIVE_UP(why);

    const uint8_t *f = NULL;
    uint32_t f_len = 0;
    struct s5 s = { 0 };
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = root + HEADER + i * entry;
        const uint8_t *t = table(entry == 8 ? le64(e) : le32(e), map, ctx, &len);
        if (!t) continue;                               /* a table that fails its checks does not exist */
        if (!f && is(t, "FACP", 4)) { f = t; f_len = len; }
        else if (is(t, "SSDT", 4)) s5_scan(t, len, &s);
    }
    if (!f) GIVE_UP("no valid FADT");
    uint64_t dsdt_pa = 0;
    fadt(f, f_len, out, &dsdt_pa);
    const uint8_t *dsdt = table(dsdt_pa, map, ctx, &len);
    if (dsdt && is(dsdt, "DSDT", 4)) { out->dsdt = dsdt; out->dsdt_len = len; }
    if (out->no_off) return;
    if (!out->dsdt) { out->no_off = "no valid DSDT"; return; }
    s5_scan(dsdt, len, &s);
    if (s.bad) out->no_off = "a \\_S5 package does not parse, or two of them differ";
    else if (!s.found) out->no_off = "no \\_S5 package";
    out->slp_typa = (uint8_t)s.typ[0];
    out->slp_typb = (uint8_t)s.typ[1];
#undef GIVE_UP
}
