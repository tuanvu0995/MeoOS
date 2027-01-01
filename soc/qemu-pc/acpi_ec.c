/* The EC, its SMBus host controller and the Smart Battery: see acpi_ec.h. Only reads and the EC's query command
 * are sent; nothing of the EC or the battery is written except the SMBus controller's own request registers.
 * Sources: ACPI specification 6.x chapter 12 (EC and its SMBus host controller), Smart Battery Data and Charger
 * specifications 1.1. */
#include "acpi_ec.h"

/* EC status port bits and commands (ACPI 6.x section 12.2) */
#define EC_OBF      0x01        /* a byte waits in the data port */
#define EC_IBF      0x02        /* the EC has not taken the last byte yet */
#define EC_SCI_EVT  0x20        /* an event waits for the query command */
#define EC_READ     0x80
#define EC_WRITE    0x81
#define EC_QUERY    0x84
#define EC_WAIT_US  100000      /* for one byte */
#define EC_STEP_US  10          /* while the answer is likely to come at once, */
#define EC_SLOW_US  1000        /* then in steps long enough for the caller to sleep */

/* SMBus host controller registers, from its base (ACPI 6.x section 12.9) */
#define SMB_ADDR    2
#define SMB_CMD     3
#define SMB_DATA    4
#define SMB_BCNT    36
#define SMB_READ_WORD  0x09
#define SMB_READ_BLOCK 0x0b
#define SMB_DONE    0x80
#define SMB_STATUS  0x1f        /* 0: the transfer went well */
#define SMB_WAIT_MS 1000
#define SMB_BLOCK_MAX 32
#define SMB_SETTLE_US 5         /* a short pause before a transfer */
#define SMB_TRIES   3           /* a battery that is busy does not acknowledge its address */
#define SMB_RETRY_US  10000

/* Smart Battery commands */
#define SB_MODE         0x03
#define SB_TEMPERATURE  0x08    /* 0.1 K */
#define SB_CURRENT      0x0a
#define SB_VOLTAGE      0x09
#define SB_REMAINING    0x0f
#define SB_FULL         0x10
#define SB_TO_EMPTY     0x12
#define SB_TO_FULL      0x13
#define SB_STATUS       0x16
#define SB_CYCLES       0x17
#define SB_DESIGN       0x18
#define SB_MODE_MWH     0x8000  /* capacities in 10 mWh */
#define SB_FULLY_CHARGED 0x20
#define SB_DISCHARGING  0x40
#define SB_NO_TIME      0xffff
#define CHARGER_STATUS  0x13
#define CHARGER_AC      0x8000

static bool wait_for(const struct ec_io *ec, uint8_t mask, uint8_t want)
{
    for (unsigned t = 0, step; t < EC_WAIT_US; t += step) {
        if ((ec->in(ec->ctx, ec->cmd) & mask) == want) return true;
        step = t < EC_SLOW_US ? EC_STEP_US : EC_SLOW_US;
        ec->wait_us(ec->ctx, step);
    }
    return false;
}

/* A byte left in the data port by an earlier, broken transaction would be taken for the answer */
static void drop_stale(const struct ec_io *ec)
{
    if (ec->in(ec->ctx, ec->cmd) & EC_OBF) (void)ec->in(ec->ctx, ec->data);
}

static bool send(const struct ec_io *ec, uint16_t port, uint8_t v)
{
    if (!wait_for(ec, EC_IBF, 0)) return false;
    ec->out(ec->ctx, port, v);
    return true;
}

bool ec_read(const struct ec_io *ec, uint8_t addr, uint8_t *v)
{
    drop_stale(ec);
    if (!send(ec, ec->cmd, EC_READ) || !send(ec, ec->data, addr) || !wait_for(ec, EC_OBF, EC_OBF)) return false;
    *v = ec->in(ec->ctx, ec->data);
    return true;
}

int ec_query(const struct ec_io *ec)
{
    if (!(ec->in(ec->ctx, ec->cmd) & EC_SCI_EVT)) return 0;
    drop_stale(ec);
    if (!send(ec, ec->cmd, EC_QUERY) || !wait_for(ec, EC_OBF, EC_OBF)) return -1;
    return ec->in(ec->ctx, ec->data);
}

int ec_field_read(const struct ec_io *ec, const struct ec_field *f)
{
    unsigned shift = f->bit % 8;
    if (!f->name[0] || !f->bits || shift + f->bits > 8 || f->bit / 8 > 0xff) return -1;
    uint8_t v;
    if (!ec_read(ec, (uint8_t)(f->bit / 8), &v)) return -1;
    return (v >> shift) & ((1u << f->bits) - 1);
}

/* ---- SMBus ---- */

/* Written from the ACPI specification, section 12.9, "SMBus Host Controller Interface via Embedded Controller":
 * the address, command and count registers are set first, writing the protocol register starts the transfer, and
 * the controller sets the protocol register back to 0 when the status register holds the result. The status is
 * waited for as well: a controller may free the protocol register before it has written how the transfer ended. */

static bool ec_write(const struct ec_io *ec, uint8_t addr, uint8_t v)
{
    drop_stale(ec);
    return send(ec, ec->cmd, EC_WRITE) && send(ec, ec->data, addr) && send(ec, ec->data, v) && wait_for(ec, EC_IBF, 0);
}

static bool smb_idle(const struct ec_io *ec, uint8_t base)
{
    uint8_t protocol;
    return ec_read(ec, (uint8_t)(base + SMB_PRTCL), &protocol) && protocol == 0;
}

static struct smb_fault fault;

struct smb_fault smb_last_fault(void) { return fault; }

static bool failed(const char *why, uint8_t dev, uint8_t cmd, uint8_t status)
{
    fault = (struct smb_fault){ why, dev, cmd, status };
    return false;
}

/* One attempt at a transfer that reads from a device */
static bool smb_try(const struct ec_io *ec, uint8_t base, uint8_t protocol, uint8_t dev, uint8_t cmd)
{
    /* somebody's transfer is running: leave it alone */
    uint8_t busy;
    if (!ec_read(ec, (uint8_t)(base + SMB_PRTCL), &busy)) return failed("the EC does not answer", dev, cmd, 0);
    if (busy) return failed("the controller is busy, its protocol register", dev, cmd, busy);
    ec->wait_us(ec->ctx, SMB_SETTLE_US);
    if (!ec_write(ec, (uint8_t)(base + SMB_ADDR), (uint8_t)(dev << 1)) ||
        !ec_write(ec, (uint8_t)(base + SMB_CMD), cmd) ||
        !ec_write(ec, (uint8_t)(base + SMB_PRTCL), protocol))
        return failed("the EC did not take the request", dev, cmd, 0);
    uint8_t status = 0;
    for (unsigned ms = 0; ms <= SMB_WAIT_MS; ms++) {
        if (smb_idle(ec, base)) {
            if (!ec_read(ec, (uint8_t)(base + SMB_STS), &status)) return failed("no status", dev, cmd, 0);
            if (status & SMB_STATUS) return failed("the transfer failed", dev, cmd, status);
            if (status & SMB_DONE) return true;
        }
        ec->wait_us(ec->ctx, 1000);
    }
    return failed("the transfer did not end", dev, cmd, status);
}

static bool smb_transfer(const struct ec_io *ec, uint8_t base, uint8_t protocol, uint8_t dev, uint8_t cmd)
{
    for (unsigned t = 0; t < SMB_TRIES; t++) {
        if (t) ec->wait_us(ec->ctx, SMB_RETRY_US);
        if (smb_try(ec, base, protocol, dev, cmd)) return true;
    }
    return false;
}

bool smb_read_word(const struct ec_io *ec, uint8_t base, uint8_t dev, uint8_t cmd, uint16_t *v)
{
    uint8_t low, high;
    if (!smb_transfer(ec, base, SMB_READ_WORD, dev, cmd) || !ec_read(ec, (uint8_t)(base + SMB_DATA), &low) ||
        !ec_read(ec, (uint8_t)(base + SMB_DATA + 1), &high))
        return false;
    *v = (uint16_t)(low | high << 8);
    return true;
}

int smb_read_block(const struct ec_io *ec, uint8_t base, uint8_t dev, uint8_t cmd, uint8_t *buf)
{
    uint8_t count;
    if (!smb_transfer(ec, base, SMB_READ_BLOCK, dev, cmd) || !ec_read(ec, (uint8_t)(base + SMB_BCNT), &count))
        return -1;
    count &= 0x3f;
    if (count > SMB_BLOCK_MAX) return -1;
    for (unsigned i = 0; i < count; i++)
        if (!ec_read(ec, (uint8_t)(base + SMB_DATA + i), &buf[i])) return -1;
    return count;
}

/* ---- the battery ---- */

const char *battery_state_name(uint8_t state)
{
    switch (state) {
    case BAT_DISCHARGING: return "discharging";
    case BAT_CHARGING:    return "charging";
    case BAT_FULL:        return "full";
    case BAT_IDLE:        return "not charging";
    default:              return "unknown";
    }
}

/* The sign of the current says which way the charge goes, as in Linux sbs.c; with none, the status bits */
void sbs_battery_eval(struct battery *b, uint16_t status, uint16_t to_empty, uint16_t to_full)
{
    if (b->ma < 0 || (!b->ma && (status & SB_DISCHARGING))) b->state = BAT_DISCHARGING;
    else if (b->ma > 0) b->state = BAT_CHARGING;
    else b->state = status & SB_FULLY_CHARGED ? BAT_FULL : BAT_IDLE;
    uint16_t t = b->state == BAT_DISCHARGING ? to_empty : b->state == BAT_CHARGING ? to_full : SB_NO_TIME;
    b->minutes = t == SB_NO_TIME ? 0 : t;
    uint32_t p = b->full ? b->now * 100 / b->full : 0;
    b->percent = (uint8_t)(p > 100 ? 100 : p);
}

bool sbs_battery_read(const struct ec_io *ec, uint8_t base, struct battery *b, bool all)
{
    uint16_t mode, mv, ma, now, full, status, time = SB_NO_TIME, design = b->design, cycles = b->cycles;
    b->present = false;
    if (!smb_read_word(ec, base, SBS_BATTERY, SB_MODE, &mode) ||
        !smb_read_word(ec, base, SBS_BATTERY, SB_VOLTAGE, &mv) ||
        !smb_read_word(ec, base, SBS_BATTERY, SB_CURRENT, &ma) ||
        !smb_read_word(ec, base, SBS_BATTERY, SB_REMAINING, &now) ||
        !smb_read_word(ec, base, SBS_BATTERY, SB_FULL, &full) ||
        !smb_read_word(ec, base, SBS_BATTERY, SB_STATUS, &status))
        return false;
    if (all && (!smb_read_word(ec, base, SBS_BATTERY, SB_DESIGN, &design) ||
                !smb_read_word(ec, base, SBS_BATTERY, SB_CYCLES, &cycles)))
        return false;
    unsigned unit = mode & SB_MODE_MWH ? 10 : 1;
    b->mwh = unit == 10;
    uint16_t kelvin10;
    b->celsius = smb_read_word(ec, base, SBS_BATTERY, SB_TEMPERATURE, &kelvin10) && kelvin10 > 2731 &&
                 kelvin10 < 3731 ? (int8_t)((kelvin10 - 2731) / 10) : 0;
    b->mv = mv;
    b->ma = (int16_t)ma;
    b->now = now * unit;
    b->full = full * unit;
    b->design = design * (all ? unit : 1);
    b->cycles = cycles;
    /* only the time word that the direction needs */
    if (b->ma && !smb_read_word(ec, base, SBS_BATTERY, b->ma < 0 ? SB_TO_EMPTY : SB_TO_FULL, &time))
        time = SB_NO_TIME;              /* the charge is known without it */
    sbs_battery_eval(b, status, b->ma < 0 ? time : SB_NO_TIME, b->ma > 0 ? time : SB_NO_TIME);
    b->present = true;
    return true;
}

int sbs_ac_online(const struct ec_io *ec, uint8_t base, uint16_t *status)
{
    *status = 0;
    if (!smb_read_word(ec, base, SBS_CHARGER, CHARGER_STATUS, status)) return -1;
    return !!(*status & CHARGER_AC);
}

int sbs_ac_decide(int charger, const struct battery *b)
{
    if (charger == 1 || !b || b->state == BAT_UNKNOWN) return charger;
    return b->state != BAT_DISCHARGING;
}
