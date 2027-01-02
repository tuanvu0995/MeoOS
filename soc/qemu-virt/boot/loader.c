/* MeoOS stage loader (QEMU virt): picks the system slot, verifies it and starts it.
 *
 *   1. read the superblock and the boot state (two copies, newest valid one wins)
 *   2. a pending slot with tries left is booted on trial (tries is decremented first, so a crash,
 *      a hang followed by a power cycle, or a power cut each cost one try); with no tries left it
 *      is given up and the active slot is booted again
 *   3. the chosen slot is read into RAM and checked: header signature (Ed25519, key baked into
 *      this loader) and payload SHA-256. A slot that fails is never started.
 *   4. the kernel is told what happened through struct ab_handoff and confirms a trial slot once
 *      the system is healthy (kernel/update.c)
 *
 * This loader stands in for the device's boot ROM / first stage: nothing verifies the loader
 * itself. See docs/system/updates.md. */
#include "abboot.h"

#include "arch.h"       /* mmio_read32, mmio_write32 */
#define UART0_BASE   0x09000000u
#define VIRTIO_BASE  0x0a000000u
#define VIRTIO_SLOTS 32

void boot_jump(uint64_t entry) __attribute__((noreturn));

/* ---- the little libc the compiler, SHA-256 and monocypher need ---- */
void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *a = d; const uint8_t *b = s;
    while (n--) *a++ = *b++;
    return d;
}
void *memset(void *d, int c, size_t n)
{
    uint8_t *a = d;
    while (n--) *a++ = (uint8_t)c;
    return d;
}
int memcmp(const void *x, const void *y, size_t n)
{
    const uint8_t *a = x, *b = y;
    for (; n--; a++, b++) if (*a != *b) return *a - *b;
    return 0;
}

/* ---- console (PL011, as QEMU leaves it) ---- */
static void putc_(char c)
{
    while (mmio_read32(UART0_BASE + 0x18) & (1 << 5)) { }
    mmio_write32(UART0_BASE, (uint8_t)c);
}
static void puts_(const char *s) { for (; *s; s++) { if (*s == '\n') putc_('\r'); putc_(*s); } }
static void putu(uint32_t v)
{
    char b[11]; int i = 10;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    puts_(b + i);
}
static void put_slot(int slot) { putc_(slot == AB_SLOT_A ? 'A' : slot == AB_SLOT_B ? 'B' : '-'); }

static void halt(const char *why) __attribute__((noreturn));
static void halt(const char *why)
{
    puts_("[loader] FATAL: "); puts_(why); puts_("\n[loader] no bootable system, halted\n");
    for (;;) __asm__ volatile("wfi");
}

/* ---- virtio-blk (virtio-mmio version 2), polled ---- */
#define QN 8
struct vdesc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct vavail { uint16_t flags, idx, ring[QN]; };
struct vused { uint16_t flags, idx; struct { uint32_t id, len; } ring[QN]; };
static struct {
    uintptr_t base;
    struct vdesc desc[QN] __attribute__((aligned(16)));
    struct vavail avail __attribute__((aligned(2)));
    struct vused used __attribute__((aligned(4)));
    struct { uint32_t type, reserved; uint64_t sector; } hdr __attribute__((aligned(16)));
    volatile uint8_t status;
    uint16_t last_used;
    bool can_flush;                         /* the device offers VIRTIO_BLK_F_FLUSH and it was accepted */
    uint8_t bounce[512] __attribute__((aligned(512)));
} vb;
#define VIRTIO_BLK_F_FLUSH (1u << 9)
#define VIRTIO_BLK_T_FLUSH 4u

static void wr(unsigned off, uint32_t v) { mmio_write32(vb.base + off, v); }
static uint32_t rd(unsigned off) { return mmio_read32(vb.base + off); }

/* One request: type 0 read, 1 write, VIRTIO_BLK_T_FLUSH (no data: buf NULL, len 0) */
static int blk_req(uint32_t type, uint64_t sector, void *buf, uint32_t len)
{
    vb.hdr.type = type;
    vb.hdr.reserved = 0;
    vb.hdr.sector = sector;
    vb.status = 0xFF;
    if (len) {
        vb.desc[0] = (struct vdesc){ (uint64_t)(uintptr_t)&vb.hdr, 16, 1, 1 };
        vb.desc[1] = (struct vdesc){ (uint64_t)(uintptr_t)buf, len, (uint16_t)(type == 1 ? 1 : 3), 2 };
        vb.desc[2] = (struct vdesc){ (uint64_t)(uintptr_t)&vb.status, 1, 2, 0 };
    } else {                                /* header and status only */
        vb.desc[0] = (struct vdesc){ (uint64_t)(uintptr_t)&vb.hdr, 16, 1, 2 };
        vb.desc[2] = (struct vdesc){ (uint64_t)(uintptr_t)&vb.status, 1, 2, 0 };
    }
    vb.avail.ring[vb.avail.idx % QN] = 0;
    __sync_synchronize();
    vb.avail.idx++;
    __sync_synchronize();
    wr(0x050, 0);
    for (uint32_t spin = 0; ((volatile struct vused *)&vb.used)->idx == vb.last_used; spin++) {
        __sync_synchronize();
        if (spin > 200000000u) return -1;
    }
    vb.last_used++;
    return vb.status == 0 ? 0 : -1;
}

static int blk_io(bool write, uint64_t sector, void *buf, uint32_t len) { return blk_req(write ? 1 : 0, sector, buf, len); }

/* Ask the device to put completed writes on stable storage. Without the feature the device has
 * no volatile cache to flush (or does not say so): nothing to do. */
static int blk_flush(void) { return vb.can_flush ? blk_req(VIRTIO_BLK_T_FLUSH, 0, NULL, 0) : 0; }

/* Bring up the block device in virtio-mmio slot i; false: there is none there, or it does not come up */
static bool blk_open(int i)
{
    vb.base = VIRTIO_BASE + 0x200u * (unsigned)i;
    if (rd(0x000) != 0x74726976u || rd(0x008) != 2 || rd(0x004) != 2) return false;
    memset(&vb.avail, 0, sizeof(vb.avail));     /* the rings are reused from one device to the next */
    memset(&vb.used, 0, sizeof(vb.used));
    vb.last_used = 0;
    wr(0x070, 0); wr(0x070, 1); wr(0x070, 3);
    wr(0x014, 0);                               /* device features, bits 0-31 */
    vb.can_flush = (rd(0x010) & VIRTIO_BLK_F_FLUSH) != 0;
    wr(0x024, 1); wr(0x020, 1);                 /* VERSION_1 */
    wr(0x024, 0); wr(0x020, vb.can_flush ? VIRTIO_BLK_F_FLUSH : 0);
    wr(0x070, 11);
    if (!(rd(0x070) & 8)) return false;
    wr(0x030, 0);
    if (rd(0x034) < QN) return false;
    wr(0x038, QN);
    wr(0x080, (uint32_t)(uintptr_t)vb.desc);   wr(0x084, 0);
    wr(0x090, (uint32_t)(uintptr_t)&vb.avail); wr(0x094, 0);
    wr(0x0a0, (uint32_t)(uintptr_t)&vb.used);  wr(0x0a4, 0);
    wr(0x044, 1);
    wr(0x070, 15);
    return true;
}

/* Leave the device reset so that the kernel's driver starts from a clean state */
static void blk_stop(void) { wr(0x070, 0); }

/* The system disk, told by what is on it and never by its slot (include/rootdisk.h makes the same choice in the
 * kernel). A single disk is taken as it is, so that what is wrong with it is said below. */
static void blk_init(void)
{
    int disks = 0, systems = 0, only = -1, system = -1;
    for (int i = 0; i < VIRTIO_SLOTS; i++) {
        if (!blk_open(i)) continue;
        disks++;
        only = i;
        if (!blk_io(false, 0, vb.bounce, 512) && ab_super_present(vb.bounce)) { systems++; system = i; }
        blk_stop();
    }
    if (!disks) halt("no virtio-blk disk");
    if (systems > 1) halt("more than one disk holds a MeoOS system: start with one of them");
    if (disks > 1 && !systems) halt("none of the disks holds a MeoOS system (create one with tools/c3update.py disk)");
    if (!blk_open(disks == 1 ? only : system)) halt("the system disk does not come up");
}

/* addr is always sector aligned here; only the length may be odd (structs, the payload's tail).
 * Addresses are bytes in 64 bits; the sector number sent to the device is 64 bits as well. */
static int disk_read(uint64_t addr, void *buf, uint32_t len)
{
    uint32_t whole = len & ~511u;
    for (uint32_t off = 0; off < whole; ) {
        uint32_t n = whole - off < 0x10000u ? whole - off : 0x10000u;
        if (blk_io(false, (addr + off) / 512, (uint8_t *)buf + off, n)) return -1;
        off += n;
    }
    if (len > whole) {
        if (blk_io(false, (addr + whole) / 512, vb.bounce, 512)) return -1;
        memcpy((uint8_t *)buf + whole, vb.bounce, len - whole);
    }
    return 0;
}

static int disk_write(uint64_t addr, const void *buf, uint32_t len)     /* whole sectors only */
{
    return (addr % 512 || len % 512) ? -1 : blk_io(true, addr / 512, (void *)(uintptr_t)buf, len);
}

static const struct ab_io io = { disk_read, disk_write, blk_flush };
static struct ab_super sb;
static struct ab_boot boot;
static uint8_t scratch[0x10000] __attribute__((aligned(512)));

static int verify(int slot, struct ab_image *h, void *load)
{
    int err = ab_slot_verify(&io, &sb, slot, h, scratch, sizeof(scratch), load);
    if (load) {
        puts_("[loader] slot "); put_slot(slot); puts_(": ");
        if (err) { puts_("REJECTED ("); puts_(ab_strerror(err)); puts_(")\n"); }
        else {
            char version[AB_VERSION_TEXT];
            puts_("verified, version "); puts_(ab_version_text(h->version, version)); puts_(" ("); puts_(h->name);
            puts_("), "); putu(h->payload_size); puts_(" bytes\n");
        }
    }
    return err;
}
static enum ab_load load_slot(void *ctx, int slot, struct ab_image *h)
{
    int err = verify(slot, h, (void *)(uintptr_t)AB_LOAD_ADDR);
    return !err ? AB_LOAD_OK : err == AB_E_IO ? AB_LOAD_UNAVAILABLE : AB_LOAD_REJECTED;
}
static bool check_slot(void *ctx, int slot, struct ab_image *h) { return !verify(slot, h, NULL); }

static void erase_slot(void *ctx, int slot)
{
    memset(scratch, 0, AB_BLOCK);
    if (disk_write(sb.slot_off[slot], scratch, AB_BLOCK) || blk_flush()) puts_("[loader] WARNING: could not erase the failed slot's header\n");
}

static void event(void *ctx, enum ab_boot_event e, int slot, const struct ab_state *st)
{
    switch (e) {
    case AB_BOOT_REBUILD: puts_("[loader] no valid boot state, rebuilding it from the slots\n"); break;
    case AB_BOOT_STATE:
        puts_("[loader] state: active "); put_slot(st->active); puts_(", pending "); put_slot(st->pending);
        puts_(", tries "); putu(st->tries); puts_(", last good "); put_slot(st->last_good); puts_("\n");
        break;
    case AB_BOOT_TRY:
        puts_("[loader] trying pending slot "); put_slot(slot); puts_(" ("); putu(st->tries); puts_(" tries left after this one)\n");
        break;
    case AB_BOOT_NEVER_CONFIRMED:
        puts_("[loader] ROLLBACK: pending slot "); put_slot(slot);
        puts_(" was never confirmed, returning to slot "); put_slot(st->active); puts_("\n");
        break;
    case AB_BOOT_TRIAL_REJECTED:
        puts_("[loader] ROLLBACK: pending slot failed verification, returning to slot "); put_slot(st->active); puts_("\n");
        break;
    case AB_BOOT_FALLBACK: puts_("[loader] FALLBACK: active slot is damaged, booting slot "); put_slot(slot); puts_("\n"); break;
    case AB_BOOT_SAVE_FAILED: puts_("[loader] WARNING: could not save the boot state\n"); break;
    }
}

void loader_main(void)
{
    puts_("\n[loader] MeoOS stage loader\n");
    if (ab_pubkey_is_test)
        puts_("[loader] WARNING: TEST signing key baked in - NOT FOR RELEASE\n");
    blk_init();
    int err = ab_super_load(&io, &sb);         /* reads only: a disk that is refused here is left as it is */
    if (err == AB_E_OLDFORMAT) halt(ab_strerror(err));
    if (err == AB_E_FORMAT) halt("the disk's superblock (format 2) is damaged or inconsistent: rebuild the disk image with tools/c3update.py disk");
    if (err) halt("the disk has no MeoOS superblock (create it with tools/c3update.py disk)");

    const struct ab_boot_ops ops = { load_slot, check_slot, erase_slot, event, NULL };
    err = ab_boot_select(&io, &ops, &boot);
    if (err) halt(err == AB_BOOT_NO_STATE ? "no boot state and no valid system slot" : "no system slot passes verification");
    int slot = boot.slot;
    bool trial = boot.trial;
    const struct ab_image *img = &boot.image;

    struct ab_handoff *ho = (struct ab_handoff *)(uintptr_t)AB_HANDOFF_ADDR;
    memset(ho, 0, sizeof(*ho));
    ho->magic = AB_HANDOFF_MAGIC;
    ho->slot = (uint8_t)slot;
    ho->trial = trial;
    ho->result = boot.result;
    ho->failed_slot = boot.failed;
    ho->version = img->version;
    memcpy(ho->name, img->name, sizeof(ho->name));
    ho->crc = ab_crc32(ho, offsetof(struct ab_handoff, crc));

    puts_("[loader] booting slot "); put_slot(slot); puts_(trial ? " (trial)\n" : "\n");
    blk_stop();
    boot_jump(img->entry);
}
