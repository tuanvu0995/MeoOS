/* Intel integrated graphics, 2D display core: see igd.h for what it does. What differs by generation comes from
 * g->gen (igd_gen.h); register offsets both generations share are in igd_regs.h. No kernel calls here: the machine
 * is reached through struct igd_host and the four accessors of igd_gen.h, which the host-side test replaces with a
 * mock (IGD_MOCK).
 *
 * On hardware: "Status" in docs/graphics/intel-gpu-design.md. */
#include <string.h>
#include "igd.h"
#include "igd_gen.h"
#include "igd_regs.h"

#if defined(IGD_DUMP) && IGD_DUMP
#error "igd.c writes the GPU: a register dump build (IGD_DUMP=1) must not contain it"
#endif

#define PAGE_UP(n)   (((n) + IGD_PAGE - 1) & ~(uint64_t)(IGD_PAGE - 1))

const char *igd_strerror(int err)
{
    switch (err) {
    case IGD_OK:            return "ok";
    case IGD_E_DEVICE:      return "not a supported device";
    case IGD_E_NO_PIPE:     return "the firmware lit no screen on this GPU";
    case IGD_E_FORMAT:      return "the firmware plane is not linear XRGB8888";
    case IGD_E_LAYOUT:      return "unexpected plane layout";
    case IGD_E_NOT_BOOT_FB: return "the boot framebuffer belongs to another device";
    default:                return "unknown error";
    }
}

static uint32_t io_rd(void *ctx, uint32_t reg) { return RD((struct igd *)ctx, reg); }
static void io_wr(void *ctx, uint32_t reg, uint32_t v) { WR((struct igd *)ctx, reg, v); }
static uint64_t io_time(void *ctx) { return ((struct igd *)ctx)->host.time_us(); }
static void io_delay(void *ctx, uint32_t us) { ((struct igd *)ctx)->host.delay_us(us); }

static struct ggtt_io ggtt_of(struct igd *g)
{
    return (struct ggtt_io){ .ctx = g, .rd = io_rd, .wr = io_wr, .ram_top = g->host.ram_top,
                             .time_us = g->host.time_us ? io_time : NULL, .delay_us = g->host.delay_us ? io_delay : NULL };
}

/* ---- global GTT ----
 * The only place that hands out GTT address space and writes GTT entries. The firmware's framebuffer keeps
 * its entries, and what else the firmware mapped is not known: ours are taken from the far end of the part
 * the aperture can reach, downwards, and never over a surface an enabled plane or cursor reads. */

static uint64_t ggtt_bytes(const struct igd *g)
{
    unsigned f = (g->host.pci_ggc >> IGD_GGC_GGMS_SHIFT) & IGD_GGC_GGMS_MASK;
    uint64_t table = f ? (1ull << 20) << f : 0;         /* 2, 4 or 8 MB of 8-byte entries */
    return table / 8 * IGD_PAGE;
}

static bool pipe_powered(struct igd *g, int p)
{
    const struct igd_gen *gen = g->gen;
    if (p == g->pipe || !gen->well_state[p]) return true;  /* it shows the screen, or is always powered */
    return (RD(g, gen->well_reg[0]) | RD(g, gen->well_reg[1])) & gen->well_state[p];
}

/* Does the display engine read anything in [at, end)? Sizes are rounded up: tiled strides count tiles. */
static bool ggtt_scanned_out(struct igd *g, uint64_t at, uint64_t end)
{
    for (int p = 0; p < IGD_GEN_PIPES; p++) {
        if (!pipe_powered(g, p)) continue;
        for (int n = 0; n < g->gen->planes; n++) {
            uint32_t surf;
            uint64_t bytes = g->gen->plane_bytes(g, p, n, &surf);
            if (!bytes) continue;
            uint64_t from = surf & ~(IGD_PAGE - 1);
            /* and a little more: the engine may read past the end of a surface */
            uint64_t size = bytes + GGTT_GUARD * IGD_PAGE;
            if (at < from + size && from < end) return true;
        }
        uint32_t cursor = ggtt_cursor_bytes(RD(g, IGD_CUR_CTL(p)));
        if (cursor) {
            uint64_t from = RD(g, IGD_CUR_BASE(p)) & ~(IGD_PAGE - 1);
            if (at < from + cursor + GGTT_GUARD * IGD_PAGE && from < end) return true;
        }
    }
    return false;
}

uint32_t igd_ggtt_map(struct igd *g, uint64_t phys, size_t bytes)
{
    uint64_t len = PAGE_UP(bytes);
    /* One entry more than the memory: the display engine may read a little past the end of a surface, so the
     * entry after it must be valid. It repeats the last page. */
    if (!phys || (phys & (IGD_PAGE - 1)) || !len || g->ggtt_floor + len + IGD_PAGE > g->ggtt_top) return 0;
    uint32_t at = g->ggtt_top - (uint32_t)len - IGD_PAGE;
    struct ggtt_io io = ggtt_of(g);
    struct ggtt_pointers p;
    if (ggtt_scanned_out(g, at, g->ggtt_top) || !ggtt_pointers_look(&io, g->gen->layout, &p) ||
        ggtt_pointed_into(&p, at, g->ggtt_top)) return 0;
    uint32_t pte = IGD_GGTT_OFFSET + at / IGD_PAGE * 8;
    for (uint64_t off = 0; off < len; off += IGD_PAGE, pte += 8) WR64(g, pte, (phys + off) | IGD_PTE_PRESENT);
    WR64(g, pte, (phys + len - IGD_PAGE) | IGD_PTE_PRESENT);
    (void)RD64(g, pte);                                 /* the writes have arrived */
    WR(g, IGD_GFX_FLSH_CNTL, 1);
    g->ggtt_top = at;
    return at;
}

/* ---- taking over from the firmware ---- */

/* Check that pipe p shows a plane this driver can inherit, and note its geometry. Reads only. */
static int inspect_pipe(struct igd *g, int p, uint32_t *surf_out)
{
    const struct igd_host *host = &g->host;
    int err = g->gen->inspect(g, p);
    if (err) return err;

    uint32_t surf = RD(g, IGD_PLANE_SURF(p)) & ~(IGD_PAGE - 1);
    if (surf + PAGE_UP((uint64_t)g->pitch * g->height) > g->ggtt_end) return IGD_E_LAYOUT;

    /* Is this plane the framebuffer the boot loader told the kernel about? The firmware reports it either as
     * an address inside the aperture or as the memory behind it. */
    if (host->boot_fb_phys) {
        uint64_t backing = RD64(g, IGD_GGTT_OFFSET + surf / IGD_PAGE * 8) & IGD_PTE_ADDR_MASK;
        if (host->boot_fb_phys != host->aperture_phys + surf && host->boot_fb_phys != backing) return IGD_E_NOT_BOOT_FB;
    }
    *surf_out = surf;
    return IGD_OK;
}

int igd_attach(struct igd *g, const struct igd_host *host, unsigned flags)
{
    memset(g, 0, sizeof(*g));
    g->host = *host;
    g->gen = igd_gen_for(IGD_PCI_VENDOR, host->pci_device);
    if (!g->gen) return IGD_E_DEVICE;

    uint64_t reach = ggtt_bytes(g) < host->aperture_size ? ggtt_bytes(g) : host->aperture_size;
    if (reach > 0xfff00000ull) reach = 0xfff00000ull;   /* GTT offsets are 32 bits here */
    g->ggtt_end = (uint32_t)reach & ~(IGD_PAGE - 1);
    g->ggtt_top = g->ggtt_end;

    /* Everything up to the first GTT write only reads: a refusal leaves the firmware's screen untouched.
     * With several screens lit, the one that shows the boot framebuffer is taken. */
    int err = IGD_E_NO_PIPE;
    uint32_t surf = 0;
    for (int p = 0; p < IGD_GEN_PIPES; p++) {
        int e = inspect_pipe(g, p, &surf);
        if (e == IGD_OK) { g->pipe = p; err = IGD_OK; break; }
        if (e != IGD_E_NO_PIPE) err = e;
    }
    if (err) return err;
    uint64_t fb_bytes = PAGE_UP((uint64_t)g->pitch * g->height);

    g->buf[0].ggtt = surf;
    g->buf[0].px = host->aperture + surf;
    g->front = 0;
    g->ggtt_floor = (uint32_t)(surf + fb_bytes + IGD_PAGE);     /* keep the entry after the firmware's buffer */

    /* The firmware may have mapped more than its framebuffer (on the Rocket Lake PC: all 64 MB of stolen memory):
     * nothing is handed out below the highest entry that is present. Looked for only when something is mapped. */
    if (flags & IGD_F_CURSOR)
        for (uint32_t end = g->ggtt_end; end > g->ggtt_floor; end -= IGD_PAGE)
            if (RD64(g, IGD_GGTT_OFFSET + (end / IGD_PAGE - 1) * 8) & IGD_PTE_PRESENT) { g->ggtt_floor = end; break; }

    /* From here on the driver changes hardware state (GTT entries above the firmware's buffer). Each extra is
     * optional: without memory or GTT room the driver runs with a software cursor. */
    if (flags & IGD_F_CURSOR) {
        size_t bytes = IGD_CUR_SIZE * IGD_CUR_SIZE * 4;
        uint64_t phys = host->alloc_pages ? host->alloc_pages(bytes) : 0;
        g->cursor_ggtt = phys ? igd_ggtt_map(g, phys, bytes) : 0;
        g->has_cursor = g->cursor_ggtt != 0 && g->gen->cursor_setup(g);
    }
    return IGD_OK;
}

/* ---- the page flip buffers ---- */

const char *igd_flip_strerror(int err)
{
    switch (err) {
    case IGD_FLIP_OK:       return "ok";
    case IGD_FLIP_E_STATE:  return "the plane is not as the driver left it";
    case IGD_FLIP_E_MEMORY: return "no contiguous memory for two screen buffers";
    case IGD_FLIP_E_GGTT:   return "no range of the global GTT can be taken";
    case IGD_FLIP_E_PTE:    return "a global GTT entry does not take its value";
    default:                return "unknown error";
    }
}

static uint32_t fb_pages(const struct igd *g) { return (uint32_t)(PAGE_UP((uint64_t)g->pitch * g->height) / IGD_PAGE); }

/* Apple's firmware maps every unused entry to one page (the first of stolen memory) instead of leaving it empty.
 * Such entries count as free, and are given that page back when released. */
static bool range_free(const struct igd *g, const struct ggtt_io *io, uint32_t from, uint32_t n)
{
    if (!g->ggtt_filler) return ggtt_range_clean(io, from, n);
    for (uint32_t i = from; i < from + n; i++) {
        uint64_t v = ggtt_read(io, i);
        if (v != g->ggtt_filler && ggtt_pte_real(io, v)) return false;
    }
    return true;
}

static void range_release(const struct igd *g, const struct ggtt_io *io, uint32_t from, uint32_t n)
{
    if (!g->ggtt_filler) { (void)ggtt_clear(io, from, n); return; }
    for (uint32_t i = from; i < from + n; i++) ggtt_write(io, i, g->ggtt_filler);
}

/* A clean range for guard, buffer, guard, buffer, guard: above the firmware's block, inside the aperture, below
 * the render side. 0: none. */
static uint32_t find_range(struct igd *g, const struct ggtt_io *io, uint32_t need)
{
    uint32_t limit = g->ggtt_end / IGD_PAGE < GGTT_RENDER_ENTRY ? g->ggtt_end / IGD_PAGE : GGTT_RENDER_ENTRY;
    uint32_t block = ggtt_firmware_block(io, limit);
    /* the firmware's picture has to lie in the block: otherwise the table is not the one this was written for */
    if (!block || g->buf[0].ggtt / IGD_PAGE + fb_pages(g) > block) return 0;
    if (!g->ggtt_filler && block < limit) {
        uint64_t v = ggtt_read(io, block);
        uint32_t same = 0, other = 0;
        for (uint32_t i = block; i < limit; i++) {
            uint64_t e = ggtt_read(io, i);
            if (e == v) same++;
            else if (ggtt_pte_real(io, e)) other++;
        }
        /* only when all of the rest is that one page, and what is memory is known */
        if (io->ram_top != ~0ull && ggtt_pte_real(io, v) && !other && same > limit / 2) g->ggtt_filler = v;
    }
    struct ggtt_pointers p;
    bool looked = false;                                /* forcewake is asked for only when a range is free */
    for (uint32_t at = (block + GGTT_DISPLAY_GAP + 0x3ff) & ~0x3ffu; at + need <= limit; at += 0x400) {
        uint64_t from = (uint64_t)at * IGD_PAGE, to = (uint64_t)(at + need) * IGD_PAGE;
        if (!range_free(g, io, at, need) || ggtt_scanned_out(g, from, to)) continue;
        if (!looked && !(looked = ggtt_pointers_look(io, g->gen->layout, &p))) return 0;    /* what cannot be looked at is not taken */
        if (!ggtt_pointed_into(&p, from, to)) return at;
    }
    return 0;
}

static int map_buffers(struct igd *g)
{
    size_t bytes = (size_t)fb_pages(g) * IGD_PAGE;
    uint32_t n = fb_pages(g), need = 3 * GGTT_GUARD + 2 * n;
    if (!g->host.alloc_pages) return IGD_FLIP_E_MEMORY;
    if (!g->scratch_phys) g->scratch_phys = g->host.alloc_pages(IGD_PAGE);
    for (int i = 0; i < 2; i++)
        if (!g->buffer_phys[i]) g->buffer_phys[i] = g->host.alloc_pages(bytes);
    if (!g->scratch_phys || !g->buffer_phys[0] || !g->buffer_phys[1]) return IGD_FLIP_E_MEMORY;

    struct ggtt_io io = ggtt_of(g);
    uint32_t from = find_range(g, &io, need);
    if (!from) return IGD_FLIP_E_GGTT;
    bool took = true;
    for (uint32_t i = 0; took && i < need; i++) took = ggtt_map_page(&io, from + i, g->scratch_phys);
    for (int b = 0; took && b < 2; b++) {
        uint32_t at = from + GGTT_GUARD + (uint32_t)b * (n + GGTT_GUARD);
        for (uint32_t i = 0; took && i < n; i++) took = ggtt_map_page(&io, at + i, g->buffer_phys[b] + (uint64_t)i * IGD_PAGE);
        g->buf[1 + b].ggtt = at * IGD_PAGE;
        g->buf[1 + b].px = g->host.aperture + (size_t)at * IGD_PAGE;
    }
    if (!took) {
        range_release(g, &io, from, need);
        ggtt_flush(&io);
        return IGD_FLIP_E_PTE;
    }
    ggtt_flush(&io);
    g->flip_from = from;
    g->flip_entries = need;
    return IGD_FLIP_OK;
}

/* Show a buffer: the firmware's own (buf[0]) in its tiling, ours linear. Plane control is latched with the surface. */
static void show(struct igd *g, uint32_t ggtt)
{
    if (g->fw_tiled) {
        uint32_t ctl = RD(g, IGD_PLANE_CTL(g->pipe)) & ~g->gen->tile_mask;
        WR(g, IGD_PLANE_CTL(g->pipe), ggtt == g->buf[0].ggtt ? ctl | g->gen->tile_mask : ctl);
    }
    WR(g, IGD_PLANE_SURF(g->pipe), ggtt);
}

static uint32_t live_surface(struct igd *g) { return RD(g, IGD_PLANE_SURFLIVE(g->pipe)) & ~(IGD_PAGE - 1); }

int igd_flip_start(struct igd *g)
{
    if (g->released || g->testing) return IGD_FLIP_E_STATE;
    if (g->flip) return IGD_FLIP_OK;
    /* somebody else moved the plane, or changed what it shows: nothing is taken over */
    if ((RD(g, IGD_PLANE_SURF(g->pipe)) & ~(IGD_PAGE - 1)) != g->buf[0].ggtt || live_surface(g) != g->buf[0].ggtt ||
        (int)((RD(g, IGD_PLANE_STRIDE(g->pipe)) & g->gen->stride_mask) * g->gen->stride_unit) != g->pitch ||
        !(RD(g, IGD_PLANE_CTL(g->pipe)) & IGD_PLANE_ENABLE) ||
        (RD(g, IGD_PLANE_CTL(g->pipe)) & g->gen->tile_mask) != (g->fw_tiled ? g->gen->tile_mask : 0))
        return IGD_FLIP_E_STATE;
    if (!g->flip_entries) {
        int err = map_buffers(g);
        if (err) return err;
    }
    g->buf[1].drawn = g->buf[2].drawn = 0;
    g->front = 0;
    g->flip_pending = false;
    g->flip = true;
    return IGD_FLIP_OK;
}

/* PLANE_SURF takes effect at the next vertical blank; two frame starts, as the first may have been under way */
static bool wait_surface(struct igd *g, uint32_t surf)
{
    uint32_t start = igd_frame_count(g);
    for (int i = 0; i < 100 && (igd_frame_count(g) - start < 2 || live_surface(g) != surf); i++)
        if (g->host.delay_us) g->host.delay_us(1000);
    return igd_frame_count(g) - start >= 2 && live_surface(g) == surf;
}

bool igd_flip_stop(struct igd *g)
{
    if (!g->flip) return true;
    const struct igd_buffer *newest = &g->buf[g->front];
    g->flip = false;                                    /* from here on buf[0] is what gets drawn into */
    g->flip_pending = false;
    if (g->front && newest->drawn) {                    /* slow: the aperture is not cached. Once, on the way out */
        memcpy(g->buf[0].px, newest->px, (size_t)g->pitch * g->height);
        g->buf[0].drawn = newest->drawn;
    }
    g->front = 0;
    show(g, g->buf[0].ggtt);
    return wait_surface(g, g->buf[0].ggtt);
}

/* ---- the test's own use of the buffers ---- */

int igd_test_begin(struct igd *g)
{
    int err = igd_flip_start(g);                        /* the checks, and the buffers */
    if (err) return err;
    if (!igd_flip_stop(g)) return IGD_FLIP_E_STATE;     /* the newest picture is in the firmware's buffer */
    g->testing = true;
    return IGD_FLIP_OK;
}

uint8_t *igd_test_buffer(struct igd *g, int i) { return g->buf[1 + i].px; }

void igd_test_show(struct igd *g, int i)
{
    if (g->testing && !g->released) show(g, g->buf[1 + i].ggtt);
}

bool igd_test_live(struct igd *g, int i) { return live_surface(g) == g->buf[1 + i].ggtt; }

bool igd_test_end(struct igd *g)
{
    if (!g->testing) return true;                       /* a release took the screen back already */
    g->testing = false;
    g->buf[1].drawn = g->buf[2].drawn = 0;
    show(g, g->buf[0].ggtt);
    return wait_surface(g, g->buf[0].ggtt);
}

/* ---- presenting ---- */

uint32_t igd_frame_count(struct igd *g) { return RD(g, IGD_PIPE_FRMCNT(g->pipe)); }

/* The time the counter moves on from 'from', polled every 20 us; 0 if it does not within 50 ms (no 24 Hz frame
 * is that long) */
static uint64_t next_frame_start(struct igd *g, uint32_t from)
{
    for (uint32_t waited = 0; waited < 50000; waited += 20) {
        if (igd_frame_count(g) != from) return g->host.time_us();
        g->host.delay_us(20);
    }
    return 0;
}

uint32_t igd_refresh_mhz(struct igd *g)
{
    if (!g->host.time_us || !g->host.delay_us || !g->host.sleep_ms) return 0;
    uint32_t first = igd_frame_count(g);
    uint64_t t0 = next_frame_start(g, first);
    if (!t0) return 0;
    first = igd_frame_count(g);
    g->host.sleep_ms(IGD_REFRESH_MS);               /* wherever it ends, the next frame start is timed again */
    uint32_t last = igd_frame_count(g);
    uint64_t t1 = next_frame_start(g, last);
    if (!t1 || t1 <= t0) return 0;
    uint64_t mhz = (uint64_t)(last + 1 - first) * 1000000000ull / (t1 - t0);
    return mhz >= 24000 && mhz <= 360000 ? (uint32_t)mhz : 0;
}

bool igd_flip_done(struct igd *g)
{
    if (!g->flip_pending) return true;
    if (live_surface(g) == g->buf[g->front].ggtt) {
        g->flip_pending = false;
        return true;
    }
    if (g->host.time_us && g->host.time_us() - g->flip_at < IGD_FLIP_TIMEOUT_US) return false;
    g->lost_flips++;
    (void)igd_flip_stop(g);
    return true;
}

uint32_t igd_us_to_vblank(struct igd *g, uint32_t frame_us)
{
    uint32_t total = (RD(g, g->vtotal_reg) >> 16 & 0x1fff) + 1;
    uint32_t line = RD(g, IGD_PIPE_SCANLINE(g->pipe)) & 0x1fff;
    if (total <= (uint32_t)g->height || line >= total) return 0;
    uint32_t left = ((uint32_t)g->height + total - line) % total;
    return (uint32_t)((uint64_t)left * frame_us / total);
}

static int back(const struct igd *g) { return g->flip ? (g->front == 1 ? 2 : 1) : 0; }

static uint32_t age_of(const struct igd *g, int b) { return g->buf[b].drawn ? g->presents - g->buf[b].drawn + 1 : 0; }

uint32_t igd_buffer_age(struct igd *g) { return age_of(g, back(g)); }

uint32_t igd_mark(const struct igd *g) { return g->presents; }

bool igd_presented(struct igd *g, uint32_t mark)
{
    return igd_flip_done(g) || (int32_t)(mark - g->flip_mark) < 0;
}

static void copy(struct igd *g, struct igd_buffer *b, const void *src, int src_pitch, const struct display_rect *r, int n)
{
    if (!r || n <= 0) r = NULL, n = 0;                  /* everything */
    display_copy_rects(b->px, g->pitch, src, src_pitch, g->width, g->height, r, n);
}

void igd_present(struct igd *g, const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    if (g->released) return;
    struct igd_buffer *b = &g->buf[g->front];
    /* of a buffer of unknown content, part of a picture is no picture: it stays unknown */
    bool whole = !rects || n <= 0;
    if (src != b->px) copy(g, b, src, src_pitch, rects, n);
    g->presents++;
    b->drawn = whole || b->drawn || !g->front ? g->presents : 0;
    if (g->flip)
        for (int i = 0; i < IGD_BUFFERS; i++)
            if (i != g->front) g->buf[i].drawn = 0;
}

uint8_t *igd_draw_begin(struct igd *g, uint32_t *age)
{
    if (g->released || !igd_flip_done(g)) return NULL;
    g->drawing = back(g);
    if (age) *age = age_of(g, g->drawing);
    return g->buf[g->drawing].px;
}

void igd_draw_end(struct igd *g)
{
    if (g->released) return;                            /* given back while this frame was drawn */
    int b = back(g);
    g->presents++;
    if (b != g->drawing) {                              /* flips were switched in between: this frame is lost */
        g->buf[b].drawn = 0;
        return;
    }
    g->buf[b].drawn = g->presents;
    if (!g->flip) return;
    g->front = b;
    g->flip_mark = g->presents;
    g->flip_at = g->host.time_us ? g->host.time_us() : 0;
    g->flip_pending = true;
    show(g, g->buf[b].ggtt);                            /* takes effect at the next vertical blank */
}

bool igd_try_present(struct igd *g, const void *src, int src_pitch, const struct display_rect *rects, int n)
{
    if (g->released) return true;
    uint32_t age;
    uint8_t *px = igd_draw_begin(g, &age);
    if (!px) return false;
    copy(g, &g->buf[back(g)], src, src_pitch, rects, n);
    igd_draw_end(g);
    return true;
}

/* ---- hardware cursor ---- */

bool igd_cursor_set(struct igd *g, const uint32_t *argb, int w, int h, int hot_x, int hot_y)
{
    if (g->released || !g->has_cursor || !argb || w <= 0 || h <= 0 || w > IGD_CUR_SIZE || h > IGD_CUR_SIZE) return false;
    uint32_t *dst = (uint32_t *)(g->host.aperture + g->cursor_ggtt);
    for (int y = 0; y < IGD_CUR_SIZE; y++)
        for (int x = 0; x < IGD_CUR_SIZE; x++) {
            uint32_t c = x < w && y < h ? argb[y * w + x] : 0, a = c >> 24;
            /* the plane wants colour already multiplied by alpha */
            uint32_t r = ((c >> 16 & 0xff) * a + 127) / 255, gr = ((c >> 8 & 0xff) * a + 127) / 255, b = ((c & 0xff) * a + 127) / 255;
            dst[y * IGD_CUR_SIZE + x] = a << 24 | r << 16 | gr << 8 | b;
        }
    g->hot_x = hot_x;
    g->hot_y = hot_y;
    if (g->cursor_on) WR(g, IGD_CUR_BASE(g->pipe), g->cursor_ggtt);     /* show the new image */
    return true;
}

void igd_cursor_hide(struct igd *g)
{
    if (!g->has_cursor || !g->cursor_on) return;
    WR(g, IGD_CUR_CTL(g->pipe), IGD_CUR_MODE_OFF);
    WR(g, IGD_CUR_BASE(g->pipe), 0);                            /* arms the change */
    g->cursor_on = false;
}

void igd_cursor_move(struct igd *g, int x, int y)
{
    if (g->released || !g->has_cursor) return;
    x -= g->hot_x;
    y -= g->hot_y;
    /* A cursor that is completely off the screen must be switched off */
    if (x <= -IGD_CUR_SIZE || y <= -IGD_CUR_SIZE || x >= g->width || y >= g->height) { igd_cursor_hide(g); return; }
    uint32_t pos = (uint32_t)(x < 0 ? IGD_CUR_POS_SIGN | (uint32_t)-x : (uint32_t)x) |
                   (uint32_t)(y < 0 ? IGD_CUR_POS_SIGN | (uint32_t)-y : (uint32_t)y) << 16;
    if (!g->cursor_on) WR(g, IGD_CUR_CTL(g->pipe), IGD_CUR_MODE_64_ARGB);
    WR(g, IGD_CUR_POS(g->pipe), pos);
    WR(g, IGD_CUR_BASE(g->pipe), g->cursor_ggtt);               /* arms control, position and base together */
    g->cursor_on = true;
}

/* ---- backlight ---- */

int igd_brightness(struct igd *g, int percent)
{
    struct igd_backlight bl;
    if (g->released || !g->gen->backlight_read || !g->gen->backlight_read(g, &bl)) return -1;
    if (percent >= 0) {
        if (percent < IGD_BRIGHTNESS_MIN) percent = IGD_BRIGHTNESS_MIN;
        if (percent > 100) percent = 100;
        bl.duty = (uint32_t)(((uint64_t)bl.period * (uint32_t)percent + 50) / 100);
        g->gen->backlight_write(g, &bl, bl.duty);
    }
    return (int)(((uint64_t)bl.duty * 100 + bl.period / 2) / bl.period);
}

/* ---- giving the screen back ---- */

bool igd_release(struct igd *g, bool final)
{
    bool cursor_mapped = g->ggtt_top != g->ggtt_end;
    bool mapped = cursor_mapped || g->flip_entries;
    if (!g->flip && !mapped) return true;                       /* the firmware's plane was never touched */
    if (final) g->released = true;
    uint32_t start = igd_frame_count(g);
    if (g->has_cursor) {
        WR(g, IGD_CUR_CTL(g->pipe), IGD_CUR_MODE_OFF);
        if (final) g->gen->cursor_release(g);                   /* what the firmware did not give it */
        WR(g, IGD_CUR_BASE(g->pipe), 0);                        /* arms the change */
        g->cursor_on = false;
    }
    /* Flips end here, without a copy: whoever takes the screen draws it anew. What the firmware's buffer holds is
     * not the desktop's last picture. */
    bool shown = g->flip || g->testing || g->flip_entries;
    g->testing = false;
    if (shown) {
        show(g, g->buf[0].ggtt);
        if (g->flip) g->buf[0].drawn = 0;
        g->flip = g->flip_pending = false;
        g->front = 0;
    }
    /* Both take effect at a vertical blank. Two frame starts: the first may have been under way. */
    for (int i = 0; i < 100 && igd_frame_count(g) - start < 2; i++)
        if (g->host.delay_us) g->host.delay_us(1000);
    bool done = igd_frame_count(g) - start >= 2 && (!shown || live_surface(g) == g->buf[0].ggtt);
    /* A kernel started by kexec looks for free GTT space itself: leave no entry behind. Not while the display may
     * still read through them. */
    if (final && done && mapped) {
        struct ggtt_io io = ggtt_of(g);
        if (cursor_mapped) range_release(g, &io, g->ggtt_top / IGD_PAGE, (g->ggtt_end - g->ggtt_top) / IGD_PAGE);
        if (g->flip_entries) range_release(g, &io, g->flip_from, g->flip_entries);
        ggtt_flush(&io);
        g->ggtt_top = g->ggtt_end;
        g->flip_entries = 0;
        g->has_cursor = false;
    }
    return done;
}

/* ---- interrupts ----
 * Three levels: the master control, the display control, and the registers of each source. The line stays
 * asserted while anything enabled is pending anywhere below the master control, so there is one rule: before
 * the interrupt is routed every source of the device is off (igd_irq_quiesce()), and afterwards anything that
 * cannot be acknowledged switches the whole device off again. Only the pipe that shows the screen is enabled;
 * render (GT) interrupts get their own branch in igd_irq() when a 3D driver arrives. */

/* One block of ISR, IMR, IIR, IER: mask, disable, then drop what is latched (IIR holds two events per bit).
 * The reads make each write arrive before the next, as i915 does. */
static void irq_block_off(struct igd *g, uint32_t imr, uint32_t iir, uint32_t ier)
{
    WR(g, imr, 0xffffffffu);
    (void)RD(g, imr);
    WR(g, ier, 0);
    for (int i = 0; i < 2; i++) {
        WR(g, iir, 0xffffffffu);
        (void)RD(g, iir);
    }
}

void igd_irq_quiesce(struct igd *g)
{
    const struct igd_gen *gen = g->gen;
    uint32_t top = gen->irq_outer ? gen->irq_outer : IGD_DISPLAY_INT_CTL;
    WR(g, top, 0);                                          /* first: the line drops here */
    (void)RD(g, top);
    for (unsigned i = 0; i < gen->gt_offs; i++) WR(g, gen->gt_off[i], 0);
    for (unsigned i = 0; i < gen->gt_masks; i++) WR(g, gen->gt_mask[i], 0xffffffffu);
    if (gen->irq_outer) WR(g, IGD_DISPLAY_INT_CTL, 0);
    for (int p = 0; p < IGD_GEN_PIPES; p++)                 /* a pipe without power has nothing to say */
        if (pipe_powered(g, p)) irq_block_off(g, IGD_DE_PIPE_IMR(p), IGD_DE_PIPE_IIR(p), IGD_DE_PIPE_IER(p));
    for (unsigned i = 0; i < gen->nblocks; i++)
        irq_block_off(g, IGD_IRQ_IMR(gen->blocks[i]), IGD_IRQ_IIR(gen->blocks[i]), IGD_IRQ_IER(gen->blocks[i]));
}

void igd_irq_give_up(struct igd *g, enum igd_irq_fault why)
{
    g->irq_fault = why;
    igd_irq_quiesce(g);
}

void igd_irq_enable(struct igd *g, bool on)
{
    int p = g->pipe;
    uint32_t want = IGD_PIPE_IRQ_VBLANK | g->gen->pipe_flip_done | IGD_PIPE_IRQ_UNDERRUN;
    igd_irq_quiesce(g);
    if (!on || g->irq_fault) return;
    g->irq_frame = igd_frame_count(g);
    g->irq_count = 0;
    WR(g, IGD_DE_PIPE_IMR(p), ~want);
    WR(g, IGD_DE_PIPE_IER(p), want);
    WR(g, IGD_DISPLAY_INT_CTL, IGD_DISPLAY_INT_ENABLE);
    if (g->gen->irq_outer) WR(g, g->gen->irq_outer, IGD_MSTR_ENABLE);
}

/* The display control's pipe bit: acknowledge exactly what the pipe's IIR holds */
static uint32_t pipe_events(struct igd *g, uint32_t disp, bool *unknown)
{
    uint32_t ev = 0;
    if (disp & ~(IGD_DISPLAY_INT_ENABLE | IGD_DISPLAY_INT_PIPE(g->pipe))) *unknown = true;
    if (disp & IGD_DISPLAY_INT_PIPE(g->pipe)) {
        uint32_t iir = RD(g, IGD_DE_PIPE_IIR(g->pipe));
        WR(g, IGD_DE_PIPE_IIR(g->pipe), iir);
        if (iir & IGD_PIPE_IRQ_VBLANK) { ev |= IGD_EV_VBLANK; g->vblanks++; }
        if (iir & g->gen->pipe_flip_done) ev |= IGD_EV_FLIP_DONE;
        if (iir & IGD_PIPE_IRQ_UNDERRUN) ev |= IGD_EV_UNDERRUN;
    }
    return ev;
}

/* The order is the one the display manual gives: switch the level off, read what is pending, acknowledge,
 * switch the level back on. Where the display control is the master (no irq_outer), it is both levels. */
uint32_t igd_irq(struct igd *g)
{
    uint32_t ev = 0, disp = 0;
    bool unknown = false;
    if (g->irq_fault) return 0;                             /* the device is off; the line is another's */
    uint32_t top = g->gen->irq_outer ? g->gen->irq_outer : IGD_DISPLAY_INT_CTL;
    uint32_t master = RD(g, top);
    if (!(master & IGD_MSTR_ENABLE) || !(master & ~IGD_MSTR_ENABLE)) return 0;  /* not ours (shared line) */
    WR(g, top, 0);
    if (!g->gen->irq_outer) {
        disp = master;
        ev = pipe_events(g, disp, &unknown);
    } else {
        unknown = master & ~(IGD_MSTR_ENABLE | g->gen->irq_outer_display);
        if (master & g->gen->irq_outer_display) {
            disp = RD(g, IGD_DISPLAY_INT_CTL);
            WR(g, IGD_DISPLAY_INT_CTL, 0);
            ev = pipe_events(g, disp, &unknown);
            WR(g, IGD_DISPLAY_INT_CTL, IGD_DISPLAY_INT_ENABLE);
        }
    }
    /* A source that fires again and again is as bad as one nobody can acknowledge. The frame counter is the
     * clock: it also catches the case where the display control claims something the pipe does not show. */
    uint32_t frame = igd_frame_count(g);
    if (frame != g->irq_frame) { g->irq_frame = frame; g->irq_count = 0; }
    bool storm = ++g->irq_count > IGD_IRQ_MAX_PER_FRAME;
    if (unknown || storm) {
        g->irq_master = master;
        g->irq_display = disp;
        igd_irq_give_up(g, unknown ? IGD_IRQ_UNKNOWN : IGD_IRQ_STORM);
        return ev | IGD_EV_IRQ_OFF;
    }
    WR(g, top, IGD_MSTR_ENABLE);
    return ev;
}
