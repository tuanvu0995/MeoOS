/* What the DSDT says about the EC and the devices behind it, found by their bytes (acpi_ec.h). Recognised:
 *   Device (...) { Name (_HID, <id>) ... }          the innermost Device around the _HID is the device
 *   Name (_CRS, ResourceTemplate () { IO ... })     the EC's data port, then its command port
 *   Name (_EC, <word>)                              the SMBus controller's base in EC space (bits 15:8)
 *   OperationRegion (<r>, EmbeddedControl, ...)     with every Field (<r>, ...) of it: the EC's named fields
 *   Method (_LID) { Return (<field>) }              the same for _PSR
 * Anything else is not guessed at; the caller logs what is missing. */
#include "acpi_ec.h"
#include <stddef.h>

#define HEADER 36u
#define FIELDS_MAX 256

struct span { uint32_t start, end; };

static bool lead(uint8_t c) { return (c >= 'A' && c <= 'Z') || c == '_'; }
static bool name_char(uint8_t c) { return lead(c) || (c >= '0' && c <= '9'); }
static bool seg(const uint8_t *p) { return lead(p[0]) && name_char(p[1]) && name_char(p[2]) && name_char(p[3]); }

/* PkgLength at p[*at]: the length it gives (counted from its first byte) */
static bool pkg_length(const uint8_t *p, uint32_t len, uint32_t *at, uint32_t *size)
{
    uint32_t i = *at;
    if (i >= len) return false;
    uint32_t more = p[i] >> 6;
    if (len - i < 1 + more) return false;
    uint32_t n = more ? p[i] & 0x0f : p[i] & 0x3f;
    for (uint32_t k = 0; k < more; k++) n |= (uint32_t)p[i + 1 + k] << (4 + 8 * k);
    *size = n;
    *at = i + 1 + more;
    return true;
}

/* A NameString at p[*at]: its last segment in last (4 bytes). False: not a name. */
static bool name_string(const uint8_t *p, uint32_t len, uint32_t *at, const uint8_t **last)
{
    uint32_t i = *at;
    while (i < len && (p[i] == '\\' || p[i] == '^')) i++;
    uint32_t n = 1;
    if (i < len && p[i] == 0x2e) { n = 2; i++; }
    else if (i + 1 < len && p[i] == 0x2f) { n = p[i + 1]; i += 2; }
    if (!n || len < i || (len - i) / 4 < n) return false;
    for (uint32_t k = 0; k < n; k++) if (!seg(p + i + 4 * k)) return false;
    *last = p + i + 4 * (n - 1);
    *at = i + 4 * n;
    return true;
}

/* DeviceOp at i: its extent */
static bool device_at(const uint8_t *t, uint32_t len, uint32_t i, struct span *d)
{
    if (t[i] != 0x5b || i + 2 >= len || t[i + 1] != 0x82) return false;
    uint32_t at = i + 2, size;
    const uint8_t *name;
    if (!pkg_length(t, len, &at, &size) || size > len - (i + 2)) return false;
    uint32_t end = i + 2 + size, n = at;
    if (!name_string(t, end, &n, &name)) return false;
    d->start = i;
    d->end = end;
    return true;
}

/* The innermost Device that holds the byte at pos */
static bool device_of(const uint8_t *t, uint32_t len, uint32_t pos, struct span *out)
{
    bool found = false;
    struct span d;
    for (uint32_t i = HEADER; i + 1 < pos; i++)
        if (device_at(t, len, i, &d) && pos < d.end) { *out = d; found = true; }
    return found;
}

static bool same_span(struct span a, struct span b) { return a.start == b.start && a.end == b.end; }

static bool is(const uint8_t *p, const char *s, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (p[i] != (uint8_t)s[i]) return false;
    return true;
}

/* A compressed EISA ID as a DWordConst: three capital letters and four hex digits */
static unsigned eisa_bytes(const char *id, uint8_t *b)
{
    uint16_t v = (uint16_t)((id[0] - 0x40) << 10 | (id[1] - 0x40) << 5 | (id[2] - 0x40));
    unsigned x = 0;
    for (int k = 3; k < 7; k++) x = x << 4 | (unsigned)(id[k] <= '9' ? id[k] - '0' : id[k] - 'A' + 10);
    b[0] = 0x0c; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)v; b[3] = (uint8_t)(x >> 8); b[4] = (uint8_t)x;
    return 5;
}

static unsigned string_bytes(const char *id, uint8_t *b)
{
    b[0] = 0x0d;
    unsigned n = 1;
    while (*id) b[n++] = (uint8_t)*id++;
    b[n++] = 0;
    return n;
}

/* The first device whose _HID holds these bytes */
static bool find_hid(const uint8_t *t, uint32_t len, const uint8_t *want, unsigned n, struct span *d)
{
    for (uint32_t i = HEADER + 1; i + 4 + n <= len; i++)
        if (t[i - 1] == 0x08 && is(t + i, "_HID", 4) && is(t + i + 4, (const char *)want, n))
            return device_of(t, len, i, d);
    return false;
}

static bool find_compressed(const uint8_t *t, uint32_t len, const char *id, struct span *d)
{
    uint8_t want[16];
    return find_hid(t, len, want, eisa_bytes(id, want), d);
}

/* The device whose _HID is id: a "PNP" ID is held compressed, another one as a string */
static bool find_device(const uint8_t *t, uint32_t len, const char *id, struct span *d)
{
    uint8_t want[16];
    if (id[0] == 'P' && id[1] == 'N' && id[2] == 'P') return find_compressed(t, len, id, d);
    return find_hid(t, len, want, string_bytes(id, want), d);
}

/* Where "name" is defined (after op) in device d itself, not in a device inside it: the byte after the name */
static uint32_t find_in(const uint8_t *t, uint32_t len, struct span d, uint8_t op, const char *name)
{
    struct span in;
    for (uint32_t i = d.start + 1; i + 4 < d.end; i++) {
        if (!is(t + i, name, 4)) continue;
        if (op == 0x14) {                               /* MethodOp PkgLength Name */
            uint32_t at = i;
            while (at > d.start && i - at < 5 && t[at - 1] != 0x14) at--;
            if (t[at - 1] != 0x14) continue;
            uint32_t p = at, size;
            if (!pkg_length(t, len, &p, &size) || p != i) continue;
        } else if (t[i - 1] != op) continue;
        if (device_of(t, len, i, &in) && same_span(in, d)) return i + 4;
    }
    return 0;
}

/* ResourceTemplate: its first I/O ports, at most two; how many were found */
static unsigned crs_ports(const uint8_t *t, uint32_t len, uint32_t at, uint16_t port[2])
{
    uint32_t size, start;
    if (at >= len || t[at++] != 0x11) return 0;              /* BufferOp */
    start = at;
    if (!pkg_length(t, len, &at, &size) || size > len - start) return 0;
    uint32_t end = start + size;
    if (at < end && t[at] == 0x0a) at += 2;                       /* its size: a byte or a word constant */
    else if (at < end && t[at] == 0x0b) at += 3;
    else return 0;
    unsigned n = 0;
    while (at < end && n < 2) {
        uint8_t tag = t[at];
        if (tag & 0x80) {                                         /* a large item */
            if (end - at < 3) return 0;
            at += 3 + (t[at + 1] | (uint32_t)t[at + 2] << 8);
            continue;
        }
        uint32_t item = 1 + (tag & 7);
        if (end - at < item) return 0;
        if ((tag >> 3) == 0x0f) break;                            /* end tag */
        if ((tag >> 3) == 0x08 && item == 8) port[n++] = (uint16_t)(t[at + 2] | t[at + 3] << 8);   /* IO */
        if ((tag >> 3) == 0x09 && item == 4) port[n++] = (uint16_t)((t[at + 1] | t[at + 2] << 8) & 0x3ff);  /* FixedIO */
        at += item;
    }
    return n;
}

static bool int_const(const uint8_t *t, uint32_t len, uint32_t at, uint32_t *v)
{
    if (at >= len) return false;
    unsigned w = t[at] == 0x0a ? 1 : t[at] == 0x0b ? 2 : t[at] == 0x0c ? 4 : 0;
    if (t[at] == 0x00 || t[at] == 0x01) { *v = t[at]; return true; }
    if (!w || len - at - 1 < w) return false;
    *v = 0;
    for (unsigned k = 0; k < w; k++) *v |= (uint32_t)t[at + 1 + k] << 8 * k;
    return true;
}

/* ---- the EC's fields ---- */

struct fields {
    unsigned n;
    struct ec_field f[FIELDS_MAX];
    uint8_t region[8][4];           /* the EmbeddedControl regions' names */
    uint32_t region_base[8];
    unsigned regions;
};

static void scan_regions(const uint8_t *t, uint32_t len, struct fields *fs)
{
    for (uint32_t i = HEADER; i + 2 < len && fs->regions < 8; i++) {
        if (t[i] != 0x5b || t[i + 1] != 0x80) continue;              /* OperationRegionOp */
        uint32_t at = i + 2, base;
        const uint8_t *name;
        if (!name_string(t, len, &at, &name) || at >= len || t[at] != 0x03) continue;   /* EmbeddedControl */
        if (!int_const(t, len, at + 1, &base) || base > 0xff) continue;
        for (int k = 0; k < 4; k++) fs->region[fs->regions][k] = name[k];
        fs->region_base[fs->regions++] = base;
    }
}

static void add_field(struct fields *fs, const uint8_t *name, uint32_t bit, uint32_t bits)
{
    if (fs->n >= FIELDS_MAX || bit > 0xffff || bits > 0xff) return;
    struct ec_field *f = &fs->f[fs->n++];
    for (int k = 0; k < 4; k++) f->name[k] = (char)name[k];
    f->name[4] = 0;
    f->bit = (uint16_t)bit;
    f->bits = (uint8_t)bits;
}

/* Field (<region>, flags) { ... } of an EmbeddedControl region: the named entries and where they are */
static void scan_fields(const uint8_t *t, uint32_t len, struct fields *fs)
{
    for (uint32_t i = HEADER; i + 2 < len; i++) {
        if (t[i] != 0x5b || t[i + 1] != 0x81) continue;              /* FieldOp */
        uint32_t at = i + 2, size;
        const uint8_t *region;
        if (!pkg_length(t, len, &at, &size) || size > len - (i + 2)) continue;
        uint32_t end = i + 2 + size;
        if (!name_string(t, end, &at, &region) || at >= end) continue;
        unsigned r = 0;
        while (r < fs->regions && !is(region, (const char *)fs->region[r], 4)) r++;
        if (r == fs->regions) continue;
        at++;                                                        /* the flags */
        uint32_t bit = fs->region_base[r] * 8;
        while (at < end) {
            uint32_t bits;
            if (t[at] == 0x00) {                                     /* ReservedField: Offset () */
                at++;
                if (!pkg_length(t, end, &at, &bits)) break;
                bit += bits;
            } else if (t[at] == 0x01) at += 3;                       /* AccessField */
            else if (t[at] == 0x03) at += 4;                         /* ExtendedAccessField */
            else if (end - at >= 5 && seg(t + at)) {
                const uint8_t *name = t + at;
                at += 4;
                if (!pkg_length(t, end, &at, &bits)) break;
                add_field(fs, name, bit, bits);
                bit += bits;
            } else break;                                            /* ConnectField and the like */
        }
        i = end - 1;
    }
}

/* Method (<name>) { Return (<EC field>) } in device d; else its first bytes are kept for the log */
static void returned_field(const uint8_t *t, uint32_t len, struct span d, const char *method, const struct fields *fs,
                           struct ec_field *out, uint8_t *body, uint8_t *body_n)
{
    uint32_t at = find_in(t, len, d, 0x14, method);
    if (!at) return;
    at++;                                                            /* MethodFlags */
    uint32_t n = at;
    const uint8_t *name;
    if (at < d.end && t[at] == 0xa4 && (n = at + 1, name_string(t, d.end, &n, &name)))   /* ReturnOp */
        for (unsigned k = 0; k < fs->n; k++)
            if (is(name, fs->f[k].name, 4)) { *out = fs->f[k]; return; }
    for (*body_n = 0; *body_n < 16 && at + *body_n < d.end; (*body_n)++) body[*body_n] = t[at + *body_n];
}

void acpi_ec_scan(const uint8_t *t, uint32_t len, struct acpi_ec_info *out)
{
    static struct fields fs;        /* too big for a kernel stack; used at start only, by one caller */
    *out = (struct acpi_ec_info){ .why = "the DSDT has no EC (PNP0C09)" };
    fs = (struct fields){ 0 };
    if (!t || len <= HEADER) { out->why = "no DSDT"; return; }

    struct span ec, d;
    if (find_device(t, len, "PNP0C09", &ec)) {
        uint32_t at = find_in(t, len, ec, 0x08, "_CRS");
        uint16_t port[2];
        bool both = at && crs_ports(t, len, at, port) == 2;
        if (both) { out->data_port = port[0]; out->cmd_port = port[1]; }
        out->why = both ? NULL : "the EC has no _CRS with two I/O ports";
    }
    scan_regions(t, len, &fs);
    scan_fields(t, len, &fs);

    uint32_t v;
    if (find_device(t, len, "ACPI0001", &d)) {
        uint32_t at = find_in(t, len, d, 0x08, "_EC_");
        if (at && int_const(t, len, at, &v) && (v >> 8) <= 0xff - 40) { out->sbs = true; out->smb_base = (uint8_t)(v >> 8); }
    }
    out->sbs_battery = find_device(t, len, "ACPI0002", &d);
    out->cm_battery = find_device(t, len, "PNP0C0A", &d);
    if ((out->lid = find_device(t, len, "PNP0C0D", &d)))
        returned_field(t, len, d, "_LID", &fs, &out->lid_field, out->lid_body, &out->lid_body_n);
    if ((out->ac = find_device(t, len, "ACPI0003", &d)))
        returned_field(t, len, d, "_PSR", &fs, &out->ac_field, out->ac_body, &out->ac_body_n);
}

/* An ID of three letters and four hex digits may be held as a string or compressed (EisaId) */
bool acpi_dsdt_io_port(const uint8_t *t, uint32_t len, const char *id, uint16_t *port)
{
    struct span d;
    if (!t || len <= HEADER || (!find_device(t, len, id, &d) && !find_compressed(t, len, id, &d))) return false;
    uint32_t at = find_in(t, len, d, 0x08, "_CRS");
    uint16_t found[2];
    if (!at || !crs_ports(t, len, at, found)) return false;
    *port = found[0];
    return true;
}

/* ECDT: EC_CONTROL and EC_DATA, each a generic address in I/O space */
bool acpi_ecdt_ports(const uint8_t *e, uint32_t len, uint16_t *data, uint16_t *cmd)
{
    if (!e || len < 60 || e[36] != 1 || e[48] != 1) return false;
    uint32_t c = e[40] | (uint32_t)e[41] << 8, d = e[52] | (uint32_t)e[53] << 8;
    for (int k = 2; k < 8; k++) if (e[40 + k] || e[52 + k]) return false;
    if (!c || !d) return false;
    *cmd = (uint16_t)c;
    *data = (uint16_t)d;
    return true;
}
