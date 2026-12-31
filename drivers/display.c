/* ramfb: a framebuffer in guest RAM that QEMU scans out. It is configured through fw_cfg ("etc/ramfb"). */
#include "kernel.h"
#include "soc.h"
#include "gfx.h"
#include "display.h"
#include "page.h"

static inline uint16_t be16(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t be32(uint32_t v) { return __builtin_bswap32(v); }
static inline uint64_t be64(uint64_t v) { return __builtin_bswap64(v); }

/* fw_cfg is reached through memory (ARM64) or I/O ports (amd64): soc.h provides fwcfg_select(),
 * fwcfg_read8() and fwcfg_dma() */
static void fw_select(uint16_t sel) { fwcfg_select(sel); }
static void fw_read(void *buf, int n) { for (int i = 0; i < n; i++) ((uint8_t *)buf)[i] = fwcfg_read8(); }

struct fw_dma { uint32_t control, length; uint64_t address; } __attribute__((packed, aligned(16)));

static int fw_dma_write(uint16_t sel, const void *data, uint32_t len)
{
    static struct fw_dma d;
    d.control = be32(((uint32_t)sel << 16) | (1 << 3) | (1 << 4));      /* SELECT | WRITE */
    d.length = be32(len);
    d.address = be64(virt_to_phys(data));
    __sync_synchronize();
    fwcfg_dma(virt_to_phys(&d));
    for (int i = 0; i < 1000000; i++) {
        __sync_synchronize();
        uint32_t c = be32(((volatile struct fw_dma *)&d)->control);
        if (c & 1) return -1;           /* error */
        if (!c) return 0;
    }
    return -1;
}

static int fw_find(const char *name, uint16_t *sel)
{
    uint32_t count;
    fw_select(0x19);                    /* FW_CFG_FILE_DIR */
    fw_read(&count, 4);
    count = be32(count);
    for (uint32_t i = 0; i < count && i < 256; i++) {
        struct { uint32_t size; uint16_t select, reserved; char name[56]; } e;
        fw_read(&e, sizeof(e));
        if (!strcmp(e.name, name)) { *sel = be16(e.select); return 0; }
    }
    return -1;
}

struct ramfb_cfg { uint64_t addr; uint32_t fourcc, flags, width, height, stride; } __attribute__((packed));

/* Allocate the framebuffer and tell QEMU about it. Returns the surface or NULL if there is no ramfb device. */
static bool ramfb_init(struct gfx_surface *fb, int w, int h)
{
    uint32_t sig;
    fw_select(0);
    fw_read(&sig, 4);
    if (sig != 0x554D4551u) return false;       /* "QEMU": no fw_cfg */
    uint16_t sel;
    if (fw_find("etc/ramfb", &sel) < 0) return false;
    uint32_t *px = screen_alloc((size_t)w * h * 4);
    if (!px) return false;
    static struct ramfb_cfg cfg;
    cfg.addr = be64(virt_to_phys(px));
    cfg.fourcc = be32(0x34325258);              /* 'XR24' = XRGB8888 */
    cfg.flags = 0;
    cfg.width = be32((uint32_t)w);
    cfg.height = be32((uint32_t)h);
    cfg.stride = be32((uint32_t)w * 4);
    if (fw_dma_write(sel, &cfg, sizeof(cfg)) < 0) return false;
    gfx_surface_init(fb, px, w, h, w);
    return true;
}

/* ramfb behind the display interface (include/display.h): a plain framebuffer of the size the caller asks for */
const struct display *ramfb_display_open(int w, int h)
{
    static struct gfx_surface s;
    if (!ramfb_init(&s, w, h)) return NULL;
    struct display_fb_info fb = { .base = s.px, .width = w, .height = h, .pitch = w * 4, .format = DISPLAY_XRGB8888 };
    return display_fb_open(&fb, "ramfb");
}
