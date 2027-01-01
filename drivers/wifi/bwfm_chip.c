/* The BCM43602's backplane (bwfm.h): the cores from the enumeration ROM, their resets, the CPU's RAM, and the
 * NVRAM text. Everything goes through struct bwfm_bp, so this file has no PCI in it. */
#include "bwfm.h"
#include <string.h>

#define CC_ID_MASK          0xFFFF
#define CC_TYPE_SHIFT       28
#define EROM_MAX_WORDS      1024            /* a ROM without its end mark is not walked for ever */
#define EROM_PARTNUM(w)     (((w) >> 8) & 0xFFF)
#define EROM_REV(w)         (((w) >> 24) & 0xFF)
#define EROM_NMW(w)         (((w) >> 14) & 0x1F)
#define EROM_NSW(w)         (((w) >> 19) & 0x1F)
#define EROM_ADDR_BASE      0xFFFFF000u
#define EROM_SLAVE_TYPE(w)  (((w) >> 6) & 3)
#define EROM_SIZE_TYPE(w)   (((w) >> 4) & 3)
#define SLAVE_SLAVE         0
#define SLAVE_SWRAP         2
#define SLAVE_MWRAP         3
#define SIZE_4K             0
#define SIZE_8K             1
#define SIZE_DESC           3

static bool is_address(uint32_t w) { return (w & BWFM_EROM_TYPE_MASK & ~BWFM_EROM_ADDR_GT32) == BWFM_EROM_ADDRESS; }

static uint32_t rd(const struct bwfm_bp *bp, uint32_t a) { return bp->read(bp->arg, a); }
static void wr(const struct bwfm_bp *bp, uint32_t a, uint32_t v) { bp->write(bp->arg, a, v); }

struct erom { const struct bwfm_bp *bp; uint32_t at; unsigned left; };

static bool next(struct erom *e, uint32_t *w)
{
    if (!e->left) return false;
    e->left--;
    *w = rd(e->bp, e->at);
    e->at += 4;
    return true;
}

/* The slave address and the wrapper of the component just read: 0, 1 when there is none, -1 on a broken ROM */
static int core_addresses(struct erom *e, uint32_t *base, uint32_t *wrap)
{
    uint32_t w;
    if (!next(e, &w)) return -1;
    unsigned wraptype;
    if ((w & BWFM_EROM_TYPE_MASK) == BWFM_EROM_MASTER_PORT) wraptype = SLAVE_MWRAP;
    else if (is_address(w)) { wraptype = SLAVE_SWRAP; e->at -= 4; e->left++; }
    else { e->at -= 4; e->left++; return 1; }      /* no port and no address: a core without registers, skipped */
    *base = *wrap = 0;
    for (;;) {
        do {
            if (!next(e, &w)) return -1;
            if ((w & BWFM_EROM_TYPE_MASK) == BWFM_EROM_END) { e->at -= 4; e->left++; return 1; }  /* the scan ends there */
            if ((w & BWFM_EROM_TYPE_MASK) == BWFM_EROM_COMPONENT) { e->at -= 4; e->left++; return 1; }
        } while (!is_address(w));
        uint32_t skip;
        if (w & BWFM_EROM_ADDR_GT32 && !next(e, &skip)) return -1;
        unsigned size = EROM_SIZE_TYPE(w);
        if (size == SIZE_DESC) {
            uint32_t sz;
            if (!next(e, &sz)) return -1;
            if (sz & BWFM_EROM_ADDR_GT32 && !next(e, &skip)) return -1;
            continue;
        }
        if (size != SIZE_4K && size != SIZE_8K) continue;
        unsigned stype = EROM_SLAVE_TYPE(w);
        if (stype == SLAVE_SLAVE && !*base) *base = w & EROM_ADDR_BASE;
        if (stype == wraptype && !*wrap) *wrap = w & EROM_ADDR_BASE;
        if (*base && *wrap) return 0;
    }
}

int bwfm_chip_scan(const struct bwfm_bp *bp, struct bwfm_chip *c)
{
    memset(c, 0, sizeof *c);
    uint32_t id = rd(bp, BWFM_CHIP_BASE + BWFM_CC_CHIPID);
    if (id >> CC_TYPE_SHIFT != BWFM_CHIP_TYPE_AI) return -1;
    c->id = (uint16_t)(id & CC_ID_MASK);
    c->rev = (uint8_t)((id >> 16) & 0xF);
    struct erom e = { bp, rd(bp, BWFM_CHIP_BASE + BWFM_CC_EROMPTR), EROM_MAX_WORDS };
    uint32_t w;
    for (;;) {
        if (!next(&e, &w)) return -1;
        if ((w & BWFM_EROM_TYPE_MASK) == BWFM_EROM_END) break;
        if ((w & BWFM_EROM_TYPE_MASK) != BWFM_EROM_COMPONENT) continue;
        uint16_t core = (uint16_t)EROM_PARTNUM(w);
        if (!next(&e, &w) || (w & BWFM_EROM_TYPE_MASK) != BWFM_EROM_COMPONENT) return -1;
        uint8_t rev = (uint8_t)EROM_REV(w);
        if (EROM_NMW(w) + EROM_NSW(w) == 0 && core != BWFM_CORE_PMU && core != BWFM_CORE_GCI) continue;
        uint32_t base, wrap;
        int r = core_addresses(&e, &base, &wrap);
        if (r < 0) return -1;
        if (r > 0 || c->ncores == BWFM_MAX_CORES) continue;     /* as brcmfmac: a core without addresses is skipped */
        c->cores[c->ncores++] = (struct bwfm_core){ core, rev, base, wrap };
    }
    if (!bwfm_chip_core(c, BWFM_CORE_ARM_CR4) || !bwfm_chip_core(c, BWFM_CORE_PCIE2)) return -1;
    return 0;
}

const struct bwfm_core *bwfm_chip_core(const struct bwfm_chip *c, uint16_t id)
{
    for (unsigned i = 0; i < c->ncores; i++) if (c->cores[i].id == id) return &c->cores[i];
    return NULL;
}

bool bwfm_core_is_up(const struct bwfm_bp *bp, const struct bwfm_core *core)
{
    uint32_t ioctl = rd(bp, core->wrap + BWFM_AGENT_IOCTL);
    return (ioctl & (BWFM_IOCTL_FGC | BWFM_IOCTL_CLK)) == BWFM_IOCTL_CLK &&
           !(rd(bp, core->wrap + BWFM_AGENT_RESET_CTL) & BWFM_RESET_CTL_RESET);
}

void bwfm_core_disable(const struct bwfm_bp *bp, const struct bwfm_core *core, uint32_t prereset, uint32_t reset)
{
    if (!(rd(bp, core->wrap + BWFM_AGENT_RESET_CTL) & BWFM_RESET_CTL_RESET)) {
        wr(bp, core->wrap + BWFM_AGENT_IOCTL, prereset | BWFM_IOCTL_FGC | BWFM_IOCTL_CLK);
        rd(bp, core->wrap + BWFM_AGENT_IOCTL);
        wr(bp, core->wrap + BWFM_AGENT_RESET_CTL, BWFM_RESET_CTL_RESET);
        bp->delay_us(bp->arg, 20);
        for (int i = 0; i < 300 && rd(bp, core->wrap + BWFM_AGENT_RESET_CTL) != BWFM_RESET_CTL_RESET; i++)
            bp->delay_us(bp->arg, 10);
    }
    wr(bp, core->wrap + BWFM_AGENT_IOCTL, reset | BWFM_IOCTL_FGC | BWFM_IOCTL_CLK);
    rd(bp, core->wrap + BWFM_AGENT_IOCTL);
}

void bwfm_core_reset(const struct bwfm_bp *bp, const struct bwfm_core *core, uint32_t prereset, uint32_t reset,
                     uint32_t postreset)
{
    bwfm_core_disable(bp, core, prereset, reset);
    for (int i = 0; i < 50; i++) {
        if (!(rd(bp, core->wrap + BWFM_AGENT_RESET_CTL) & BWFM_RESET_CTL_RESET)) break;
        wr(bp, core->wrap + BWFM_AGENT_RESET_CTL, 0);
        bp->delay_us(bp->arg, 60);
    }
    wr(bp, core->wrap + BWFM_AGENT_IOCTL, postreset | BWFM_IOCTL_CLK);
    rd(bp, core->wrap + BWFM_AGENT_IOCTL);
}

uint32_t bwfm_cr4_ramsize(const struct bwfm_bp *bp, const struct bwfm_core *cr4)
{
    uint32_t cap = rd(bp, cr4->base + BWFM_CR4_CAP);
    unsigned banks = (cap & 0xF) + ((cap >> 4) & 0xF);
    uint32_t size = 0;
    for (unsigned i = 0; i < banks; i++) {
        wr(bp, cr4->base + BWFM_CR4_BANKIDX, i);
        uint32_t info = rd(bp, cr4->base + BWFM_CR4_BANKINFO);
        size += ((info & 0x7F) + 1) * ((info & 0x200) ? 1024u : 8192u);
    }
    return size;
}

void bwfm_chip_halt(const struct bwfm_bp *bp, const struct bwfm_chip *c)
{
    const struct bwfm_core *cr4 = bwfm_chip_core(c, BWFM_CORE_ARM_CR4);
    uint32_t halted = rd(bp, cr4->wrap + BWFM_AGENT_IOCTL) & BWFM_IOCTL_CPUHALT;
    bwfm_core_reset(bp, cr4, halted, BWFM_IOCTL_CPUHALT, BWFM_IOCTL_CPUHALT);
    for (unsigned i = 0; i < c->ncores; i++)
        if (c->cores[i].id == BWFM_CORE_80211)
            bwfm_core_disable(bp, &c->cores[i], BWFM_IOCTL_D11_PHYRESET | BWFM_IOCTL_D11_PHYCLOCKEN,
                              BWFM_IOCTL_D11_PHYCLOCKEN);
}

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

uint32_t bwfm_fw_ramsize(const uint8_t *fw, size_t len)
{
    if (len < BWFM_RAMSIZE_OFFSET + 8 || le32(fw + BWFM_RAMSIZE_OFFSET) != BWFM_RAMSIZE_MAGIC) return 0;
    return le32(fw + BWFM_RAMSIZE_OFFSET + 4);
}

size_t bwfm_nvram_pack(const uint8_t *text, size_t len, uint8_t *out, size_t max)
{
    if (max < len + 8) return 0;
    size_t n = 0, line = 0;
    bool skip = false;
    for (size_t i = 0; i < len; i++) {
        uint8_t ch = text[i];
        if (ch == '\n') {
            if (line) out[n++] = 0;
            line = 0;
            skip = false;
        } else if (skip || ch == '\r') {
            continue;
        } else if (ch == '#' && !line) {
            skip = true;
        } else {
            out[n++] = ch;
            line++;
        }
    }
    if (!n) return 0;
    size_t pad = ((n + 1 + 3) & ~(size_t)3) - n;     /* at least one 0: the last line may lack its newline */
    memset(out + n, 0, pad);
    n += pad;
    uint32_t words = (uint32_t)(n / 4) & 0xFFFF;
    uint32_t token = words | (~words << 16);
    for (int i = 0; i < 4; i++) out[n++] = (uint8_t)(token >> (8 * i));
    return n;
}
