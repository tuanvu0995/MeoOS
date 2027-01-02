/* soc/qemu-pc/acpi_ec.c and acpi_ec_scan.c against a fake embedded controller with an SMBus host controller and a
 * Smart Battery behind it, and a DSDT laid out the way a MacBook's is (EC, SMBus with _EC, SBS battery, lid and AC
 * whose _LID and _PSR return EC fields). */
#include <string.h>
#include "test.h"
#include "acpi_ec.h"

/* ---- the fake EC ---- */

enum { IDLE, READ_ADDR, WRITE_ADDR, WRITE_VALUE };

#define SMB 0x20

static struct {
    uint8_t mem[256];
    int state;
    uint8_t addr;
    bool obf;
    uint8_t out;
    uint8_t queries[4];
    int nq;
    bool mute;                  /* answers nothing: OBF never comes */
    int busy;                   /* polls of the protocol register before a transfer completes */
    uint16_t words[2][256];     /* [charger, battery][command] */
    bool present[2];
    int nacks;                  /* transfers that are not acknowledged before one is */
    int late;                   /* reads of the status register that find it still empty */
    char block[33];
    uint8_t order[8];           /* which SMBus registers were written, in order */
    int norder;
    unsigned waited_us;
} f;

static void smb_run(void)
{
    uint8_t dev = f.mem[SMB + 2] >> 1, cmd = f.mem[SMB + 3], protocol = f.mem[SMB + 0];
    int i = dev == SBS_CHARGER ? 0 : dev == SBS_BATTERY ? 1 : -1;
    f.mem[SMB + 1] = 0x80;                          /* done */
    if (i < 0 || !f.present[i] || (f.nacks && f.nacks--)) { f.mem[SMB + 1] |= 0x10; return; }   /* no acknowledge */
    if (protocol == 0x09) {
        f.mem[SMB + 4] = (uint8_t)f.words[i][cmd];
        f.mem[SMB + 5] = (uint8_t)(f.words[i][cmd] >> 8);
    } else {
        uint8_t n = (uint8_t)strlen(f.block);
        memcpy(&f.mem[SMB + 4], f.block, n);
        f.mem[SMB + 36] = n;
    }
}

static uint8_t fin(void *ctx, uint16_t port)
{
    if (port == 0x66) return (f.obf ? 0x01 : 0) | (f.nq ? 0x20 : 0);
    if (port != 0x62) return 0xff;
    f.obf = false;
    uint8_t v = f.out;
    if (f.addr == SMB + 1 && f.late > 0) { f.late--; v = 0; }
    if (f.addr == SMB && f.mem[SMB] && f.busy > 0 && --f.busy == 0) { smb_run(); f.mem[SMB] = 0; }
    return v;
}

static void fout(void *ctx, uint16_t port, uint8_t v)
{
    if (f.mute) return;
    if (port == 0x66) {
        if (v == 0x80) f.state = READ_ADDR;
        else if (v == 0x81) f.state = WRITE_ADDR;
        else if (v == 0x84) {
            f.out = f.nq ? f.queries[0] : 0;
            if (f.nq) memmove(f.queries, f.queries + 1, (size_t)--f.nq);
            f.obf = true;
        }
        return;
    }
    if (f.state == READ_ADDR) { f.addr = v; f.out = f.mem[v]; f.obf = true; f.state = IDLE; }
    else if (f.state == WRITE_ADDR) { f.addr = v; f.state = WRITE_VALUE; }
    else if (f.state == WRITE_VALUE) {
        f.mem[f.addr] = v;
        f.state = IDLE;
        if (f.addr >= SMB && f.addr < SMB + 4 && f.norder < 8) f.order[f.norder++] = (uint8_t)(f.addr - SMB);
        if (f.addr == SMB && v) {
            f.mem[SMB + 1] = 0;
            if (!f.busy) { smb_run(); f.mem[SMB] = 0; }
        }
    }
}

static void fwait(void *ctx, unsigned us) { f.waited_us += us; }

static const struct ec_io ec = { fin, fout, fwait, NULL, 0x62, 0x66 };

static void reset(void)
{
    memset(&f, 0, sizeof f);
    f.present[0] = f.present[1] = true;
}

static void battery(uint16_t mode, uint16_t mv, int16_t ma, uint16_t now, uint16_t full, uint16_t status,
                    uint16_t to_empty, uint16_t to_full)
{
    uint16_t *w = f.words[1];
    w[0x08] = 3042; w[0x03] = mode; w[0x09] = mv; w[0x0a] = (uint16_t)ma; w[0x0f] = now; w[0x10] = full; w[0x16] = status;
    w[0x12] = to_empty; w[0x13] = to_full; w[0x18] = 5500; w[0x17] = 321;
}

/* ---- a DSDT ---- */

static uint8_t t[1024];
static unsigned n;
static unsigned open_at[8], depth;

static void b(const char *s, unsigned k) { memcpy(t + n, s, k); n += k; }
static void byte(uint8_t v) { t[n++] = v; }
static void pkg(void) { open_at[depth++] = n; n += 2; }               /* always a two-byte PkgLength */
static void end(void)
{
    unsigned at = open_at[--depth], len = n - at;
    t[at] = (uint8_t)(0x40 | (len & 0x0f));
    t[at + 1] = (uint8_t)(len >> 4);
}
static void device(const char *name) { byte(0x5b); byte(0x82); pkg(); b(name, 4); }
static void hid_eisa(const uint8_t id[4]) { byte(0x08); b("_HID", 4); byte(0x0c); b((const char *)id, 4); }
static void hid_str(const char *id) { byte(0x08); b("_HID", 4); byte(0x0d); b(id, (unsigned)strlen(id) + 1); }
static void method_return(const char *name, const char *field)
{
    byte(0x14); pkg(); b(name, 4); byte(0x00); byte(0xa4); b(field, 4); end();
}

static unsigned build_dsdt(bool lid_is_plain)
{
    static const uint8_t ec_id[4] = { 0x41, 0xd0, 0x0c, 0x09 }, lid_id[4] = { 0x41, 0xd0, 0x0c, 0x0d };
    memset(t, 0, sizeof t);
    n = 36;
    memcpy(t, "DSDT", 4);
    device("EC__");
        hid_eisa(ec_id);
        byte(0x08); b("_CRS", 4); byte(0x11); pkg(); byte(0x0a); byte(18);
            { static const uint8_t io[] = { 0x47, 1, 0x62, 0, 0x62, 0, 0, 1, 0x47, 1, 0x66, 0, 0x66, 0, 0, 1, 0x79, 0 };
              b((const char *)io, sizeof io); }
        end();
        byte(0x5b); byte(0x80); b("ECOR", 4); byte(0x03); byte(0x00); byte(0x0b); byte(0xff); byte(0x00);
        byte(0x5b); byte(0x81); pkg(); b("ECOR", 4); byte(0x01);
            byte(0x00); byte(0x08);                                   /* Offset (1) */
            b("LSTE", 4); byte(1); b("RPWR", 4); byte(1);
            byte(0x00); byte(6);
            b("ECVS", 4); byte(8);
        end();
        device("SMB0");
            hid_str("ACPI0001");
            byte(0x08); b("_EC_", 4); byte(0x0b); byte(0x10); byte(0x20);
            device("SBS0"); hid_str("ACPI0002"); end();
        end();
    end();
    device("LID0");
        hid_eisa(lid_id);
        if (lid_is_plain) method_return("_LID", "LSTE");
        else { byte(0x14); pkg(); b("_LID", 4); byte(0x00); byte(0xa0); b("LSTE", 4); byte(0xa4); byte(0x01); end(); }
    end();
    device("SMC_");
        hid_str("APP0001");
        byte(0x08); b("_CRS", 4); byte(0x11); pkg(); byte(0x0a); byte(10);
            { static const uint8_t io[] = { 0x47, 1, 0x00, 0x03, 0x00, 0x03, 1, 0x20, 0x79, 0 };
              b((const char *)io, sizeof io); }
        end();
    end();
    device("ADP1");
        hid_str("ACPI0003");
        method_return("_PSR", "RPWR");
    end();
    memcpy(t + 4, &n, 4);
    return n;
}

int main(void)
{
    struct acpi_ec_info info;
    SECTION("the DSDT of a MacBook");
    unsigned len = build_dsdt(true);
    acpi_ec_scan(t, len, &info);
    CHECK(info.why == NULL);
    CHECK(info.data_port == 0x62 && info.cmd_port == 0x66);
    CHECK(info.sbs && info.smb_base == 0x20 && info.sbs_battery && !info.cm_battery);
    CHECK(info.lid && !strcmp(info.lid_field.name, "LSTE") && info.lid_field.bit == 8 && info.lid_field.bits == 1);
    CHECK(info.ac && !strcmp(info.ac_field.name, "RPWR") && info.ac_field.bit == 9 && info.ac_field.bits == 1);

    uint16_t port = 0;
    CHECK(acpi_dsdt_io_port(t, len, "APP0001", &port) && port == 0x300);
    CHECK(!acpi_dsdt_io_port(t, len, "APP0002", &port) && !acpi_dsdt_io_port(NULL, 0, "APP0001", &port));

    SECTION("a _LID that does more than Return keeps its bytes");
    len = build_dsdt(false);
    acpi_ec_scan(t, len, &info);
    CHECK(info.lid && !info.lid_field.name[0] && info.lid_body_n > 0 && info.lid_body[0] == 0xa0);
    CHECK(!strcmp(info.ac_field.name, "RPWR"));

    SECTION("no DSDT, a cut DSDT, no EC");
    acpi_ec_scan(NULL, 0, &info);
    CHECK(info.why && !info.lid && !info.sbs);
    for (unsigned cut = 36; cut < len; cut += 7) { acpi_ec_scan(t, cut, &info); CHECK(cut > 60 || info.why); }
    memset(t + 36, 0, len - 36);
    acpi_ec_scan(t, len, &info);
    CHECK(info.why && !info.lid && !info.ac);

    SECTION("EC fields and reads");
    reset();
    f.mem[1] = 0x01;
    struct ec_field lid = { "LSTE", 8, 1 }, ac = { "RPWR", 9, 1 }, wide = { "BAD_", 6, 4 };
    CHECK(ec_field_read(&ec, &lid) == 1 && ec_field_read(&ec, &ac) == 0);
    f.mem[1] = 0x02;
    CHECK(ec_field_read(&ec, &lid) == 0 && ec_field_read(&ec, &ac) == 1);
    CHECK(ec_field_read(&ec, &wide) == -1);
    f.obf = true; f.out = 0x5a;                                      /* a byte left over */
    uint8_t v;
    f.mem[7] = 0x33;
    CHECK(ec_read(&ec, 7, &v) && v == 0x33);

    SECTION("a silent EC: false, bounded");
    reset();
    f.mute = true;
    CHECK(!ec_read(&ec, 1, &v));
    CHECK(f.waited_us <= 100000 + 1000);
    f.nq = 1; f.queries[0] = 0x51;
    CHECK(ec_query(&ec) == -1);

    SECTION("queries");
    reset();
    CHECK(ec_query(&ec) == 0);
    f.nq = 2; f.queries[0] = 0x51; f.queries[1] = 0x80;
    CHECK(ec_query(&ec) == 0x51 && ec_query(&ec) == 0x80 && ec_query(&ec) == 0);

    SECTION("an SMBus word: order of the registers, a slow controller");
    reset();
    f.words[1][0x09] = 12345;
    uint16_t w;
    CHECK(smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w) && w == 12345);
    CHECK(f.norder == 3 && f.order[0] == 2 && f.order[1] == 3 && f.order[2] == 0);
    CHECK(f.mem[SMB + 2] == SBS_BATTERY << 1);
    f.busy = 5;
    f.mem[SMB + 1] = 0x80;                                          /* DONE of the last transfer still set */
    f.words[1][0x09] = 11111;
    CHECK(smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w) && w == 11111);
    f.present[1] = false;
    CHECK(!smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w));
    f.mem[SMB] = 0x09;                                              /* a transfer still running: none started */
    f.present[1] = true;
    f.norder = 0;
    CHECK(!smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w) && f.norder == 0);
    CHECK(smb_last_fault().status == 0x09);                         /* the protocol that sits there */

    SECTION("a battery that does not acknowledge at once is asked again");
    reset();
    f.words[1][0x09] = 222;
    f.nacks = 2;
    CHECK(smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w) && w == 222);
    f.nacks = 3;
    CHECK(!smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w));
    CHECK(smb_last_fault().cmd == 0x09 && smb_last_fault().dev == SBS_BATTERY && (smb_last_fault().status & 0x1f) == 0x10);

    SECTION("a status written after the protocol register is freed is waited for");
    reset();
    f.words[1][0x09] = 333;
    f.late = 5;
    CHECK(smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w) && w == 333);
    f.late = 1 << 30;
    CHECK(!smb_read_word(&ec, SMB, SBS_BATTERY, 0x09, &w));
    CHECK(smb_last_fault().status == 0 && !strcmp(smb_last_fault().why, "the transfer did not end"));

    SECTION("an SMBus block");
    reset();
    strcpy(f.block, "bq20z451");
    uint8_t name[33];
    int k = smb_read_block(&ec, SMB, SBS_BATTERY, 0x21, name);
    CHECK(k == 8 && !memcmp(name, "bq20z451", 8));

    SECTION("the battery, discharging, in 10 mWh");
    reset();
    battery(0x8000, 12345, -1500, 4000, 5000, 0x40, 185, 0xffff);
    struct battery bat = { 0 };
    CHECK(sbs_battery_read(&ec, SMB, &bat, true));
    CHECK(bat.present && bat.mwh && bat.percent == 80 && bat.state == BAT_DISCHARGING && bat.minutes == 185);
    CHECK(bat.mv == 12345 && bat.ma == -1500 && bat.now == 40000 && bat.full == 50000);
    CHECK(bat.design == 55000 && bat.cycles == 321 && bat.celsius == 31);
    CHECK(!strcmp(battery_state_name(bat.state), "discharging"));

    SECTION("charging in mAh; design kept when not asked for");
    battery(0, 12600, 1000, 3000, 6000, 0, 0xffff, 60);
    CHECK(sbs_battery_read(&ec, SMB, &bat, false));
    CHECK(!bat.mwh && bat.percent == 50 && bat.state == BAT_CHARGING && bat.minutes == 60 && bat.design == 55000);

    SECTION("full, idle, over 100, no time");
    battery(0, 12600, 0, 6100, 6000, 0x20, 0xffff, 0xffff);
    CHECK(sbs_battery_read(&ec, SMB, &bat, false));
    CHECK(bat.state == BAT_FULL && bat.percent == 100 && bat.minutes == 0);
    battery(0, 12600, 0, 3000, 6000, 0, 0xffff, 0xffff);
    CHECK(sbs_battery_read(&ec, SMB, &bat, false) && bat.state == BAT_IDLE);
    battery(0, 12600, -200, 3000, 6000, 0x40, 0xffff, 0xffff);
    CHECK(sbs_battery_read(&ec, SMB, &bat, false) && bat.state == BAT_DISCHARGING && bat.minutes == 0);
    battery(0, 12600, 0, 3000, 0, 0x40, 0xffff, 0xffff);
    CHECK(sbs_battery_read(&ec, SMB, &bat, false) && bat.state == BAT_DISCHARGING && bat.percent == 0);
    f.present[1] = false;
    CHECK(!sbs_battery_read(&ec, SMB, &bat, false) && !bat.present);

    SECTION("the charger says AC");
    reset();
    uint16_t status;
    f.words[0][0x13] = 0x8000;
    CHECK(sbs_ac_online(&ec, SMB, &status) == 1 && status == 0x8000);
    f.words[0][0x13] = 0x0001;
    CHECK(sbs_ac_online(&ec, SMB, &status) == 0 && status == 0x0001);
    f.present[0] = false;
    CHECK(sbs_ac_online(&ec, SMB, &status) == -1);

    SECTION("the battery corrects a charger that says offline");
    struct battery full = { .state = BAT_FULL }, used = { .state = BAT_DISCHARGING };
    CHECK(sbs_ac_decide(0, &full) == 1 && sbs_ac_decide(-1, &full) == 1);
    CHECK(sbs_ac_decide(0, &used) == 0 && sbs_ac_decide(-1, &used) == 0);
    CHECK(sbs_ac_decide(1, &used) == 1);
    CHECK(sbs_ac_decide(0, NULL) == 0 && sbs_ac_decide(-1, NULL) == -1);

    SECTION("ECDT");
    uint8_t e[65] = { 'E', 'C', 'D', 'T' };
    e[36] = 1; e[40] = 0x66; e[48] = 1; e[52] = 0x62;
    uint16_t dp = 0, cp = 0;
    CHECK(acpi_ecdt_ports(e, sizeof e, &dp, &cp) && dp == 0x62 && cp == 0x66);
    e[36] = 0;                                                      /* memory space: not used */
    CHECK(!acpi_ecdt_ports(e, sizeof e, &dp, &cp));
    CHECK(!acpi_ecdt_ports(e, 40, &dp, &cp) && !acpi_ecdt_ports(NULL, 0, &dp, &cp));
    return test_end("acpi_ec_test");
}
