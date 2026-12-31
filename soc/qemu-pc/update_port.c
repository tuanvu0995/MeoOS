/* QEMU PC (amd64): the platform half of system updates (struct update_port, include/update.h).
 * On an installed disk the UEFI stage (arch/x86_64/efi.c) is the loader: it starts a slot and leaves
 * x86_ab_handoff. The slots and the boot state are partitions of that disk. A USB stick and a virtio disk
 * keep their own layout and are reached as before; a kernel on them is not started from a slot. */
#include "c3os.h"
#include "update.h"
#include "usb/usb.h"
#include "win.h"
#include "disks.h"
#include "bootinfo.h"
#include "slotload.h"

int      vblk_sys_write(uint64_t addr, const void *buf, uint32_t len);
int      vblk_raw_read(uint64_t addr, void *buf, uint32_t len);
void     vblk_protect_system(uint64_t end);
void     vblk_lock_readonly(uint64_t start, uint64_t end);
uint32_t vblk_refused_writes(void);

/* The disk side: the driver of the disk the root file system is on, virtio-blk or (root_on_usb, set by
 * platform_rootdev()) the root view of a USB disk */
bool root_on_usb;
/* An installed internal disk: what the updater may write is the boot state and the two slots, nothing else. The
 * guard keeps the running slot closed; kernel/disks.c allows the three ranges only. */
static bool partitioned;
static struct ab_guard guard;
static uint64_t disk_sectors;
static struct slot_layout at_boot;      /* the table as layout() read it */

static bool slot_read(void *ctx, uint64_t lba, void *buf, uint32_t len) { return !disk_root_read(lba * 512, buf, len); }

static bool layout(struct ab_super *sb, uint64_t *state_base)
{
    uint64_t data, data_len;
    if (root_on_usb || !disk_root_data(&data, &data_len)) return false;
    static uint8_t work[4096];
    disk_sectors = disk_root_sectors();
    const struct slot_disk d = { .read = slot_read, .block_size = 512, .blocks = disk_sectors };
    struct slot_layout l;
    memset(&l, 0, sizeof(l));
    if (slot_find(&d, &l, work) != SLOT_OK) return false;
    at_boot = l;
    memset(sb, 0, sizeof(*sb));
    sb->slot_off[0] = l.slot_off[0];
    sb->slot_off[1] = l.slot_off[1];
    sb->slot_size = l.slot_size;
    sb->data_off = data;
    sb->data_size = data_len;
    *state_base = l.state_off;
    disk_root_allow(l.state_off, l.state_size);
    disk_root_allow(l.slot_off[0], l.slot_size);
    disk_root_allow(l.slot_off[1], l.slot_size);
    uint64_t end = l.state_off + l.state_size;
    for (unsigned i = 0; i < 2; i++) if (l.slot_off[i] + l.slot_size > end) end = l.slot_off[i] + l.slot_size;
    ab_guard_protect_system(&guard, end);
    partitioned = true;
    return true;
}

/* The table still names the same disk and the same places: asked of the disk list and of the loader's own walk */
static bool unchanged(void)
{
    if (!partitioned) return true;
    static uint8_t work[4096];
    const struct slot_disk d = { .read = slot_read, .block_size = 512, .blocks = disk_sectors };
    struct slot_layout now;
    memset(&now, 0, sizeof(now));
    return disk_root_unchanged() && slot_find(&d, &now, work) == SLOT_OK && !memcmp(&now, &at_boot, sizeof(now));
}

static int disk_read(uint64_t addr, void *buf, uint32_t len)
{
    if (partitioned) return disk_root_read(addr, buf, len);
    return root_on_usb ? usb_root_read(addr, buf, len) : vblk_raw_read(addr, buf, len);
}
static int disk_sys_write(uint64_t addr, const void *buf, uint32_t len)
{
    if (partitioned) return ab_write_allowed(&guard, addr, len, true) ? disk_root_sys_write(addr, buf, len) : BLK_EROFS;
    return root_on_usb ? usb_root_sys_write(addr, buf, len) : vblk_sys_write(addr, buf, len);
}
static void disk_protect_system(uint64_t end)
{
    if (partitioned) ab_guard_protect_system(&guard, end);
    else if (root_on_usb) usb_root_protect_system(end);
    else vblk_protect_system(end);
}
static void disk_lock_readonly(uint64_t start, uint64_t end)
{
    if (partitioned) ab_guard_lock_readonly(&guard, start, end);
    else if (root_on_usb) usb_root_lock_readonly(start, end);
    else vblk_lock_readonly(start, end);
}
static uint32_t disk_refused_writes(void)
{
    if (partitioned) return guard.refused;
    return root_on_usb ? usb_root_refused_writes() : vblk_refused_writes();
}

static const struct ab_handoff *handoff(void) { return x86_ab_handoff.magic == AB_HANDOFF_MAGIC ? &x86_ab_handoff : NULL; }
/* The display server is the system's face: no GUI, not healthy. It counts only as the task that the
 * server itself recorded and that init started as its service; *instance tells one start of it
 * from the next. */
static bool gui_up(uint32_t *instance)
{
    int id;
    return win_server_task(&id, instance) && init_started(id, *instance);
}

const struct update_port update_port = {
    .layout = layout,
    .unchanged = unchanged,
    .read = disk_read,
    .sys_write = disk_sys_write,
    .protect_system = disk_protect_system,
    .lock_readonly = disk_lock_readonly,
    .refused_writes = disk_refused_writes,
    .handoff = handoff,
    .healthy = gui_up,
};
