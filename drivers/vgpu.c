/* virtio-gpu (virtio 1.2, section 5.7) over virtio-pci: finding the device and the 3D calls of vgpu.h. The
 * control queue is in vgpu_queue.c and the display backend (the 2D commands) in vgpu_display.c; all go through
 * vgpu_core.h. PCI, because the host-visible window of 3D is a PCI shared memory region, which virtio-mmio
 * devices on this machine do not have. QEMU options: -device virtio-gpu-pci (display only) or
 * -device virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true (display and Vulkan), docs/graphics/virtio-gpu.md.
 *
 * Completion comes by interrupt (polled where the line cannot be routed). The map of the window is touched with
 * interrupts masked; everything else here is per call. */
#include "kernel.h"
#include "c3os.h"
#include "pci.h"
#include "virtio.h"
#include "vgpu.h"
#include "vgpu_core.h"

#define F_VIRGL             (1u << 0)
#define F_RESOURCE_BLOB     (1u << 3)
#define F_CONTEXT_INIT      (1u << 4)
#define F_BLOB_ALIGNMENT    (1u << 5)
#define F_NEEDED            (F_VIRGL | F_RESOURCE_BLOB | F_CONTEXT_INIT)

#define CFG_NUM_CAPSETS     12
#define CFG_BLOB_ALIGN      16
#define SHM_HOST_VISIBLE    1

#define CMD_GET_CAPSET_INFO 0x0108
#define CMD_GET_CAPSET      0x0109
#define CMD_UNREF           0x0102
#define CMD_CREATE_BLOB     0x010c
#define CMD_CTX_CREATE      0x0200
#define CMD_CTX_DESTROY     0x0201
#define CMD_CTX_ATTACH      0x0202
#define CMD_CTX_DETACH      0x0203
#define CMD_MAP_BLOB        0x0208
#define CMD_UNMAP_BLOB      0x0209
#define RESP_OK_CAPSET_INFO 0x1102
#define RESP_OK_CAPSET      0x1103
#define RESP_OK_MAP_INFO    0x1106

#define FLAG_RING_IDX       2u          /* the fence belongs to a timeline of the context */
#define BLOB_MEM_HOST3D     2
#define MAP_CACHE_MASK      0x0f
#define MAP_CACHE_CACHED    1

#define CURSOR_QUEUE_SIZE   8
#define HOST_PAGE           16384u      /* Apple Silicon hosts: the smallest blob the host can map */
#define IO_BLOCK            0x200000u   /* what the kernel's cached mapping of the window is made of */
#define WINDOW_UNITS        (VGPU_WINDOW_MAX / HOST_PAGE)   /* the window is given out in units of blob_align */

struct cmd_capset_info { struct vgpu_hdr h; uint32_t index, pad; };
struct resp_capset_info { struct vgpu_hdr h; uint32_t id, max_version, max_size, pad; };
struct cmd_capset { struct vgpu_hdr h; uint32_t id, version; };
struct cmd_ctx_create { struct vgpu_hdr h; uint32_t nlen, context_init; char name[64]; };
struct cmd_blob { struct vgpu_hdr h; uint32_t res_id, blob_mem, blob_flags, nr_entries; uint64_t blob_id, size; };
struct cmd_res { struct vgpu_hdr h; uint32_t res_id, pad; };
struct cmd_map { struct vgpu_hdr h; uint32_t res_id, pad; uint64_t offset; };
struct resp_map { struct vgpu_hdr h; uint32_t map_info, pad; };
struct cmd_submit { struct vgpu_hdr h; uint32_t size, pad; };
_Static_assert(sizeof(struct vgpu_hdr) == 24, "virtio-gpu header");
_Static_assert(sizeof(struct cmd_submit) + VGPU_SUBMIT_MAX <= VGPU_PAGE, "submit fits the request page");

static struct {
    bool ready, has3d;
    struct virtio_dev dev;
    struct virtq cq;                    /* cursor */
    bool has_cursorq;
    struct vgpu_info info;
    uint32_t next_ctx, next_res;
    uint64_t used[WINDOW_UNITS / 64];   /* one bit per unit of the window */
} g;

static void isr(void *arg)
{
    if (virtio_irq_ack(&g.dev) & 1) vgpu_poll();
}

struct virtq *vgpu_cursor_queue(void) { return g.ready && !vgpu_queue_dead() && g.has_cursorq ? &g.cq : NULL; }
uint32_t vgpu_new_resource_id(void) { return __sync_add_and_fetch(&g.next_res, 1); }

static int res_cmd(uint32_t type, uint32_t ctx, uint32_t res_id)
{
    struct cmd_res *c = vgpu_cmd_begin(type, ctx, sizeof(*c));
    c->res_id = res_id;
    return vgpu_cmd_finish(c, sizeof(*c));
}

const struct vgpu_info *vgpu_info(void) { return g.ready && g.has3d && !vgpu_queue_dead() ? &g.info : NULL; }

int vgpu_capset(uint32_t id, void *buf, uint32_t max, uint32_t *len)
{
    if (!vgpu_info()) return -1;
    for (uint32_t i = 0; i < g.info.num_capsets; i++) {
        struct cmd_capset_info *ci = vgpu_cmd_begin(CMD_GET_CAPSET_INFO, 0, sizeof(*ci));
        ci->index = i;
        int r = vgpu_cmd_exchange(ci, sizeof(*ci), RESP_OK_CAPSET_INFO);
        struct resp_capset_info info = *(const struct resp_capset_info *)vgpu_cmd_response(ci);
        vgpu_cmd_end(ci);
        if (r) return r;
        if (info.id != id) continue;
        if (info.max_size > VGPU_PAGE - sizeof(struct vgpu_hdr)) return -3;
        struct cmd_capset *cc = vgpu_cmd_begin(CMD_GET_CAPSET, 0, sizeof(*cc));
        cc->id = id;
        cc->version = info.max_version;
        r = vgpu_cmd_exchange(cc, sizeof(*cc), RESP_OK_CAPSET);
        if (!r) {
            uint32_t got = vgpu_cmd_response_len(cc) - (uint32_t)sizeof(struct vgpu_hdr);
            if (got > info.max_size) got = info.max_size;
            *len = got < max ? got : max;
            memcpy(buf, (const uint8_t *)vgpu_cmd_response(cc) + sizeof(struct vgpu_hdr), *len);
        }
        vgpu_cmd_end(cc);
        return r;
    }
    return -2;
}

int vgpu_ctx_create(uint32_t capset_id, const char *name, uint32_t *ctx)
{
    if (!vgpu_info()) return -1;
    uint32_t id = __sync_add_and_fetch(&g.next_ctx, 1);
    struct cmd_ctx_create *c = vgpu_cmd_begin(CMD_CTX_CREATE, id, sizeof(*c));
    c->context_init = capset_id;
    strlcpy(c->name, name, sizeof(c->name));
    c->nlen = (uint32_t)strlen(c->name);
    int r = vgpu_cmd_finish(c, sizeof(*c));
    if (!r) *ctx = id;
    return r;
}

int vgpu_ctx_destroy(uint32_t ctx)
{
    if (!vgpu_info()) return -1;
    void *c = vgpu_cmd_begin(CMD_CTX_DESTROY, ctx, sizeof(struct vgpu_hdr));
    return vgpu_cmd_finish(c, sizeof(struct vgpu_hdr));
}

static bool unit_used(uint64_t i) { return g.used[i / 64] >> (i % 64) & 1; }

static void units_mark(uint64_t offset, uint64_t size, bool used)
{
    irq_state_t f = arch_irq_save();
    for (uint64_t i = offset / g.info.blob_align; i < (offset + size) / g.info.blob_align; i++) {
        if (used) g.used[i / 64] |= 1ull << (i % 64);
        else g.used[i / 64] &= ~(1ull << (i % 64));
    }
    arch_irq_restore(f);
}

/* First fit in the window: 'size' is a multiple of blob_align. The offset, or -1. */
static int64_t window_alloc(uint64_t size)
{
    uint64_t limit = g.info.shm_len < VGPU_WINDOW_MAX ? g.info.shm_len : VGPU_WINDOW_MAX;
    uint64_t units = limit / g.info.blob_align, need = size / g.info.blob_align, run = 0;
    int64_t found = -1;
    irq_state_t f = arch_irq_save();
    for (uint64_t i = 0; i < units && found < 0; i++) {
        if (i % 64 == 0 && g.used[i / 64] == ~0ull) { i += 63; run = 0; continue; }
        run = unit_used(i) ? 0 : run + 1;
        if (run == need) found = (int64_t)((i + 1 - need) * g.info.blob_align);
    }
    if (found >= 0) units_mark((uint64_t)found, size, true);
    arch_irq_restore(f);
    return found;
}

/* Put blob 'res' into the window and map it for the kernel. 0, or a negative value with nothing left behind,
 * except after -1: the device may still map it, so the range is never handed out again. */
static int blob_map(uint32_t ctx, uint32_t res, uint64_t size, struct vgpu_blob *b)
{
    int64_t off = window_alloc(size);
    if (off < 0) return -3;

    struct cmd_map *cm = vgpu_cmd_begin(CMD_MAP_BLOB, ctx, sizeof(*cm));
    cm->res_id = res;
    cm->offset = (uint64_t)off;
    int r = vgpu_cmd_exchange(cm, sizeof(*cm), RESP_OK_MAP_INFO);
    uint32_t cache = r ? 0 : ((const struct resp_map *)vgpu_cmd_response(cm))->map_info & MAP_CACHE_MASK;
    vgpu_cmd_end(cm);
    if (r) {
        if (r != -1) units_mark((uint64_t)off, size, false);
        return r;
    }

    /* Only host-cached memory is used: the host of a Venus blob is ordinary memory */
    uint64_t at = g.info.shm_addr + (uint64_t)off, first = at & ~(uint64_t)(IO_BLOCK - 1);
    uint64_t span = (at + size - first + IO_BLOCK - 1) & ~(uint64_t)(IO_BLOCK - 1);
    uint8_t *ptr = cache == MAP_CACHE_CACHED ? arch_map_io(first, span, IO_CACHED) : NULL;
    if (!ptr) {
        kprintf("[gpu] cannot map a blob (host cache type %u)\n", (unsigned)cache);
        if (!res_cmd(CMD_UNMAP_BLOB, ctx, res)) units_mark((uint64_t)off, size, false);
        return -2;
    }
    b->offset = (uint64_t)off;
    b->ptr = ptr + (at - first);
    return 0;
}

int vgpu_blob_create(uint32_t ctx, uint64_t blob_id, uint32_t flags, uint64_t size, struct vgpu_blob *b)
{
    if (!vgpu_info()) return -1;
    if (!size || size > g.info.shm_len) return -3;
    size = (size + g.info.blob_align - 1) & ~(uint64_t)(g.info.blob_align - 1);
    uint32_t res = vgpu_new_resource_id();

    struct cmd_blob *cb = vgpu_cmd_begin(CMD_CREATE_BLOB, ctx, sizeof(*cb));
    cb->res_id = res;
    cb->blob_mem = BLOB_MEM_HOST3D;
    cb->blob_flags = flags;
    cb->blob_id = blob_id;
    cb->size = size;
    int r = vgpu_cmd_finish(cb, sizeof(*cb));
    if (r) return r;
    if ((r = res_cmd(CMD_CTX_ATTACH, ctx, res))) goto unref;
    *b = (struct vgpu_blob){ .res_id = res, .size = size };
    if ((flags & VGPU_BLOB_MAPPABLE) && (r = blob_map(ctx, res, size, b))) goto detach;
    return 0;
detach:
    res_cmd(CMD_CTX_DETACH, ctx, res);
unref:
    res_cmd(CMD_UNREF, ctx, res);
    return r;
}

int vgpu_blob_destroy(uint32_t ctx, struct vgpu_blob *b)
{
    if (!vgpu_info()) return -1;
    int r = 0;
    if (b->ptr) {
        r = res_cmd(CMD_UNMAP_BLOB, ctx, b->res_id);
        if (!r) units_mark(b->offset, b->size, false);      /* else the range may still be mapped */
    }
    int d = res_cmd(CMD_CTX_DETACH, ctx, b->res_id);
    int u = res_cmd(CMD_UNREF, ctx, b->res_id);
    memset(b, 0, sizeof(*b));
    return r ? r : d ? d : u;
}

int vgpu_blob_share(uint32_t ctx, const struct vgpu_blob *b, bool on)
{
    return vgpu_info() ? res_cmd(on ? CMD_CTX_ATTACH : CMD_CTX_DETACH, ctx, b->res_id) : -1;
}

/* A request for 'len' bytes of commands on timeline 'ring' of the context, with a fence */
static struct cmd_submit *submit_begin(uint32_t ctx, uint8_t ring, const void *cmds, uint32_t len)
{
    struct cmd_submit *c = vgpu_cmd_begin(VGPU_CMD_SUBMIT_3D, ctx, sizeof(*c));
    c->size = len;
    if (len) memcpy(c + 1, cmds, len);
    c->h.flags = VGPU_FLAG_FENCE | FLAG_RING_IDX;
    c->h.ring_idx = ring;
    return c;
}

static int submit_check(uint32_t len)
{
    if (!vgpu_info()) return -1;
    return len > VGPU_SUBMIT_MAX || (len & 3) ? -3 : 0;
}

int vgpu_submit(uint32_t ctx, const void *cmds, uint32_t len)
{
    int r = submit_check(len);
    if (r) return r;
    /* timeline 0: signalled by the renderer as soon as it has consumed the commands */
    struct cmd_submit *c = submit_begin(ctx, 0, cmds, len);
    return vgpu_cmd_finish(c, sizeof(*c) + len);
}

int vgpu_submit_async(uint32_t ctx, uint8_t ring, const void *cmds, uint32_t len, vgpu_done_fn done, void *arg)
{
    int r = submit_check(len);
    if (r) return r;
    struct cmd_submit *c = submit_begin(ctx, ring, cmds, len);
    return vgpu_cmd_send(c, sizeof(*c) + len, done, arg);
}

/* The 3D calls need blobs in a host-visible window the guest can reach; the display needs neither */
static bool probe_3d(uint32_t feat)
{
    uint64_t addr, len;
    if ((feat & F_NEEDED) != F_NEEDED) return false;
    if (!virtio_shm_region(&g.dev, SHM_HOST_VISIBLE, &addr, &len) || addr + len > 0x40000000ull) {
        kprintf("[gpu] no host-visible memory below 1 GB (QEMU: hostmem=256M): no 3D\n");
        return false;
    }
    uint32_t align = feat & F_BLOB_ALIGNMENT ? virtio_cfg_r32(&g.dev, CFG_BLOB_ALIGN) : 0;
    if (align < HOST_PAGE || (align & (align - 1))) align = HOST_PAGE;
    g.info.num_capsets = virtio_cfg_r32(&g.dev, CFG_NUM_CAPSETS);
    g.info.blob_align = align;
    g.info.shm_addr = addr;
    g.info.shm_len = len;
    return true;
}

static bool probe(void)
{
    if (!virtio_find_pci(V_ID_GPU, 0, &g.dev)) return false;
    uint32_t feat;
    if (!virtio_begin(&g.dev, F_NEEDED | F_BLOB_ALIGNMENT, &feat)) return false;
    if (!vgpu_queue_init(&g.dev)) return false;
    g.info.features = feat;
    g.has3d = probe_3d(feat);
    g.info.irq = virtio_irq_request(&g.dev, isr, NULL);
    vgpu_queue_set_irq(g.info.irq);
    g.has_cursorq = virtio_queue(&g.cq, &g.dev, 1, CURSOR_QUEUE_SIZE);
    if (g.has_cursorq) VQ_AVAIL_FLAGS(&g.cq) = 1;         /* its completions are collected, never waited for */
    virtio_ready(&g.dev);
    g.ready = true;
    kprintf("[gpu] virtio-gpu: features 0x%x, %s\n", (unsigned)feat, g.info.irq ? "interrupt" : "polled");
    if (g.has3d)
        kprintf("[gpu] 3D: %u capsets, blob alignment %u, %u MB host-visible at 0x%llx\n", (unsigned)g.info.num_capsets,
                (unsigned)g.info.blob_align, (unsigned)(g.info.shm_len >> 20), (unsigned long long)g.info.shm_addr);
    return true;
}

/* Called by the display server when it opens the display, its only caller: no lock. Not from platform start-up:
 * the device is not needed before then. */
/* For the boot screen (display_open_early): reads the PCI list only, the device is not touched */
bool vgpu_device_present(void)
{
    const struct pci_match m = { 0x1af4, 0x1040 + V_ID_GPU, PCI_ANY, PCI_ANY, PCI_ANY };
    return pci_find(&m, 0) != NULL;
}

bool vgpu_probe(void)
{
    static bool probed;
    if (!probed) {
        probed = true;
        probe();
    }
    return g.ready && !vgpu_queue_dead();
}

APP_DEFINE(gpu, "[test]", "virtio-gpu: state, or run its self test", CMD_ROOT, 0)
{
    const struct vgpu_info *i = vgpu_info();
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "test"))) return USAGE;
    if (!i) { printf("no virtio-gpu with 3D\n"); return argc == 2; }
    if (argc == 2) {
        /* Not ended half way (Ctrl-C, a closed session): the test gives back what it made. It is short, and a
         * stuck device does not keep the task: the calls fail then. */
        task_nokill_enter();
        int r = vgpu_selftest();
        task_nokill_leave();
        return r ? 1 : 0;
    }
    printf("features 0x%x, %u capsets, blob alignment %u, %u MB host-visible, %s\n", (unsigned)i->features,
           (unsigned)i->num_capsets, (unsigned)i->blob_align, (unsigned)(i->shm_len >> 20),
           i->irq ? "interrupt" : "polled");
    return 0;
}
