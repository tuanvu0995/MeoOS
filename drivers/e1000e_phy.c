/* e1000e: the PHY, reached over the MDI control register. The management engine uses the same interface, so
 * every access happens while the driver holds the software ownership flag. */
#include "e1000e_hw.h"

#define MDIC_WRITE      (1u << 26)
#define MDIC_READ       (2u << 26)
#define MDIC_READY      (1u << 28)
#define MDIC_ERROR      (1u << 30)
#define PAGE_SELECT     31
#define PAGED_FROM      768             /* I219: these pages answer on address 1, lower ones on the chip's */
#define MDIC_TIMEOUT_US 100000
#define MDIC_SPIN_US    1000            /* a transaction takes well under this; then the wait sleeps */
#define RETRY_MS        1000
#define RETRY_MAX_MS    60000

/* The PHY is only touched from tasks (the start and the driver's own), so a long wait sleeps: the driver's task
 * has a higher priority than the desktop. */
static bool mdic_wait(uint32_t *v)
{
    uint64_t start = platform_time_us();
    for (;;) {
        platform_delay_us(50);
        *v = e1000e_rd(MDIC);
        if (*v & MDIC_READY) return true;
        uint64_t waited = platform_time_us() - start;
        if (waited >= MDIC_TIMEOUT_US) return false;
        if (waited >= MDIC_SPIN_US) task_sleep(1);
    }
}

static bool mdic(uint32_t cmd, unsigned addr, unsigned reg, uint16_t *val)
{
    e1000e_wr(MDIC, cmd | (addr << 21) | (reg << 16) | (cmd == MDIC_WRITE ? *val : 0));
    uint32_t v;
    bool ok = mdic_wait(&v) && !(v & MDIC_ERROR);
    if (ok && cmd == MDIC_READ) *val = (uint16_t)v;
    /* the chipset's MAC can hand out the previous result when the next transaction follows at once */
    if (e1000e_nic.chip->pch) platform_delay_us(100);
    return ok;
}

/* The address a register answers on, with its page selected. Registers 0 to 15 need no page. */
static bool select_page(unsigned phy_reg, unsigned *addr)
{
    unsigned page = phy_reg >> 5, reg = phy_reg & 31;
    *addr = page >= PAGED_FROM ? 1 : e1000e_nic.chip->phy_addr;
    if (reg <= 15 || !e1000e_nic.chip->pch) return true;
    uint16_t sel = (uint16_t)((page == PAGED_FROM ? 0 : page) << 5);
    return mdic(MDIC_WRITE, 1, PAGE_SELECT, &sel);
}

bool e1000e_phy_read(unsigned phy_reg, uint16_t *val)
{
    unsigned addr;
    return select_page(phy_reg, &addr) && mdic(MDIC_READ, addr, phy_reg & 31, val);
}

/* A value read as all ones means nothing drives the bus; callers never write such a value back */
bool e1000e_phy_write(unsigned phy_reg, uint16_t val)
{
    unsigned addr;
    return select_page(phy_reg, &addr) && mdic(MDIC_WRITE, addr, phy_reg & 31, &val);
}

/* Wait until the ownership flag reads as wanted. The holder may keep it for long: the wait sleeps. */
static bool swflag_wait(bool set, unsigned ms)
{
    uint64_t end = platform_time_us() + ms * 1000ull;
    while (!!(e1000e_rd(EXTCNF_CTRL) & EXTCNF_SWFLAG) != set) {
        if (platform_time_us() >= end) return false;
        task_sleep(1);
    }
    return true;
}

void e1000e_phy_release(void) { e1000e_wr(EXTCNF_CTRL, e1000e_rd(EXTCNF_CTRL) & ~EXTCNF_SWFLAG); }

/* The flag is taken when nobody holds it, and it is ours only if it then reads back as set */
bool e1000e_phy_acquire(void)
{
    if (!swflag_wait(false, 100)) return false;
    e1000e_set(EXTCNF_CTRL, EXTCNF_SWFLAG);
    if (swflag_wait(true, 1000)) return true;
    e1000e_phy_release();
    return false;
}

/* The firmware may leave the PHY powered down when its own network stack is off. Only the IEEE control
 * register is written, only while there is no link, and never from a value that reads as all ones. */
static void phy_restart(void)
{
    uint16_t id1, id2, ctl;
    if (!e1000e_phy_read(PHY_ID1, &id1) || !e1000e_phy_read(PHY_ID2, &id2) || !e1000e_phy_read(PHY_CONTROL, &ctl) ||
        id1 == 0xFFFF || ctl == 0xFFFF) {
        kprintf("[e1000e] the PHY does not answer on MDIO address %u\n", e1000e_nic.chip->phy_addr);
        return;
    }
    kprintf("[e1000e] PHY id %04x:%04x, control %04x\n", id1, id2, ctl);
    if (e1000e_rd(STATUS) & STATUS_LU) return;
    ctl = (uint16_t)((ctl & ~BMCR_POWERDOWN) | BMCR_ANENABLE | BMCR_ANRESTART);
    if (!e1000e_phy_write(PHY_CONTROL, ctl)) kprintf("[e1000e] cannot restart auto-negotiation\n");
}

bool e1000e_phy_wake(void)
{
    if (!e1000e_phy_acquire()) return false;
    phy_restart();
    e1000e_phy_release();
    return true;
}

/* The wait doubles up to RETRY_MAX_MS, so that a PHY that stays held costs next to nothing. One line is logged
 * when the waiting starts and one when it ends. */
void e1000e_phy_later(struct e1000e_retry *r, const char *what)
{
    if (!r->wait_ms) kprintf("[e1000e] the PHY is held by firmware or hardware, trying again later: %s\n", what);
    r->wait_ms = !r->wait_ms ? RETRY_MS : r->wait_ms < RETRY_MAX_MS / 2 ? r->wait_ms * 2 : RETRY_MAX_MS;
    r->at_us = platform_time_us() + r->wait_ms * 1000ull;
}

void e1000e_phy_done(struct e1000e_retry *r, const char *what)
{
    if (r->wait_ms) kprintf("[e1000e] the PHY is free again: writing the %s\n", what);
    r->wait_ms = 0;
}
