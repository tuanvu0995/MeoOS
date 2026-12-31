/* Self test of drivers/vgpu.c against the Venus renderer ("gpu test"): a capability set, a context, a blob and
 * two Venus commands whose reply the host must write into the blob, which proves that both sides see the same
 * memory and that the fence comes after the work.
 *
 * The command encoding is venus-protocol's: little-endian 32-bit units, a command is its type and flags, a
 * pointer argument is a 64-bit 0 or 1 followed by what it points to. */
#include "kernel.h"
#include "page.h"
#include "vgpu.h"
#include "vgpu_core.h"

#define VK_ENUMERATE_INSTANCE_VERSION   137
#define VK_SET_REPLY_COMMAND_STREAM     178
#define VK_GENERATE_REPLY               1
#define BLOB_BYTES                      16384
#define PATTERN                         0x5a17c0deu
#define IN_FLIGHT                       (3 * VGPU_FENCES_MAX)   /* more than fit: submitting has to wait */
#define ASYNC_WAIT_MS                   5000

#define STEP(ok, ...) do { bool ok_ = (ok); kprintf("[gpu] test %s: ", ok_ ? "ok  " : "FAIL"); \
                           kprintf(__VA_ARGS__); kprintf("\n"); if (!ok_) goto out; } while (0)

/* Callbacks run one at a time (interrupts masked). On the heap, and left there if one is still missing: the
 * device may answer after the test is over. */
struct pending { sem_t all; int left; int failed; };

static void on_done(void *arg, bool ok)
{
    struct pending *p = arg;
    if (!ok) p->failed++;
    if (!--p->left) sem_post(&p->all);
}

/* Many submissions without waiting, with other commands of the queue between them */
static bool async_test(uint32_t ctx)
{
    static const uint32_t cmds[] = { VK_ENUMERATE_INSTANCE_VERSION, 0, 1, 0 };     /* no reply wanted */
    struct pending *p = kmalloc_owner(sizeof(*p), OWNER_KERNEL);
    if (!p) return false;
    sem_init(&p->all, 0);
    p->left = IN_FLIGHT;
    p->failed = 0;
    int sent = 0;
    uint32_t len, caps[1];
    bool others = true;
    for (; sent < IN_FLIGHT; sent++) {
        if (vgpu_submit_async(ctx, 0, cmds, sizeof(cmds), on_done, p)) break;
        if (sent % 8 == 0 && vgpu_capset(VGPU_CAPSET_VENUS, caps, sizeof(caps), &len)) others = false;
    }
    irq_state_t f = arch_irq_save();
    p->left -= IN_FLIGHT - sent;            /* what was never sent does not answer */
    if (!p->left && sent < IN_FLIGHT) sem_post(&p->all);
    arch_irq_restore(f);

    bool all = false;
    for (int ms = 0; !all && ms < ASYNC_WAIT_MS; ms += 10) {
        vgpu_poll();
        all = sem_wait_timeout(&p->all, 10);
    }
    bool ok = all && sent == IN_FLIGHT && !p->failed && others;
    if (all) kfree(p);
    return ok;
}

/* A frame from a host-visible blob to the screen without a copy (only where the screen is on this device) */
static bool scanout_test(uint32_t ctx)
{
    uint32_t bytes = vgpu_display_bytes();
    struct vgpu_blob blob = { 0 };
    uint32_t *back = screen_alloc(bytes);
    bool ok = back && !vgpu_blob_create(ctx, 0, VGPU_BLOB_MAPPABLE, bytes, &blob);
    if (ok) ok = !vgpu_display_selftest(blob.ptr, back);
    if (blob.res_id && vgpu_blob_destroy(ctx, &blob)) ok = false;
    screen_free(back, bytes);
    return ok;
}

int vgpu_selftest(void)
{
    uint32_t ctx = 0, len = 0, caps[8];
    struct vgpu_blob b = { 0 };
    int result = -1;

    int r = vgpu_capset(VGPU_CAPSET_VENUS, caps, sizeof(caps), &len);
    STEP(!r && len >= 16, "Venus capset: wire format %u, Vulkan XML %u.%u.%u", r ? 0u : (unsigned)caps[0],
         r ? 0u : (unsigned)(caps[1] >> 22), r ? 0u : (unsigned)(caps[1] >> 12 & 0x3ff),
         r ? 0u : (unsigned)(caps[1] & 0xfff));
    r = vgpu_ctx_create(VGPU_CAPSET_VENUS, "selftest", &ctx);
    STEP(!r, "Venus context %u", (unsigned)ctx);
    r = vgpu_blob_create(ctx, 0, VGPU_BLOB_MAPPABLE, BLOB_BYTES, &b);
    STEP(!r, "blob %u: %u bytes at window offset 0x%x", (unsigned)b.res_id, (unsigned)b.size, (unsigned)b.offset);

    volatile uint32_t *reply = b.ptr;
    reply[0] = PATTERN;
    reply[BLOB_BYTES / 4 - 1] = ~PATTERN;
    STEP(reply[0] == PATTERN && reply[BLOB_BYTES / 4 - 1] == ~PATTERN, "blob reads back what was written");
    for (int i = 0; i < 8; i++) reply[i] = 0;

    const uint32_t cmds[] = {
        /* vkSetReplyCommandStreamMESA({ resourceId, offset, size }) */
        VK_SET_REPLY_COMMAND_STREAM, 0, 1, 0, b.res_id, 0, 0, BLOB_BYTES, 0,
        /* vkEnumerateInstanceVersion(pApiVersion), with a reply */
        VK_ENUMERATE_INSTANCE_VERSION, VK_GENERATE_REPLY, 1, 0,
    };
    r = vgpu_submit(ctx, cmds, sizeof(cmds));
    STEP(!r, "commands submitted, fence signalled");

    /* reply: command type, VkResult, pointer (64 bit), version */
    __sync_synchronize();
    uint32_t v = reply[4];
    STEP(reply[0] == VK_ENUMERATE_INSTANCE_VERSION && !reply[1] && reply[2] == 1 && v >> 22 == 1,
         "host wrote the reply into the blob: Vulkan %u.%u.%u", (unsigned)(v >> 22), (unsigned)(v >> 12 & 0x3ff),
         (unsigned)(v & 0xfff));
    STEP(async_test(ctx), "%u submissions without waiting, all fences signalled", (unsigned)IN_FLIGHT);
    if (vgpu_display_bytes()) STEP(scanout_test(ctx), "the screen shows a blob without a copy");
    result = 0;
out:
    if (b.res_id && vgpu_blob_destroy(ctx, &b)) result = -1;
    if (ctx && vgpu_ctx_destroy(ctx)) result = -1;
    kprintf("[gpu] self test %s\n", result ? "FAILED" : "passed");
    return result;
}
