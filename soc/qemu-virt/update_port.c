/* QEMU virt (ARM64): the platform half of system updates (struct update_port, include/update.h).
 * Disk access and write protection come from vblk.c, the loader's handoff from a fixed RAM address,
 * and "update fetch" from QEMU's fw_cfg. */
#include "c3os.h"
#include "soc.h"
#include "ab.h"
#include "win.h"
#include "update.h"
#include "usb/usb.h"

int      vblk_sys_write(uint64_t addr, const void *buf, uint32_t len);
int      vblk_raw_read(uint64_t addr, void *buf, uint32_t len);
void     vblk_protect_system(uint64_t end);
void     vblk_lock_readonly(uint64_t start, uint64_t end);
uint32_t vblk_refused_writes(void);

/* The disk side: the driver of the disk the root file system is on, virtio-blk or (root_on_usb, set by
 * platform_rootdev()) the root view of a USB disk */
bool root_on_usb;
static int      disk_read(uint64_t addr, void *buf, uint32_t len) { return root_on_usb ? usb_root_read(addr, buf, len) : vblk_raw_read(addr, buf, len); }
static int      disk_sys_write(uint64_t addr, const void *buf, uint32_t len) { return root_on_usb ? usb_root_sys_write(addr, buf, len) : vblk_sys_write(addr, buf, len); }
static void     disk_protect_system(uint64_t end) { if (root_on_usb) usb_root_protect_system(end); else vblk_protect_system(end); }
static void     disk_lock_readonly(uint64_t start, uint64_t end) { if (root_on_usb) usb_root_lock_readonly(start, end); else vblk_lock_readonly(start, end); }
static uint32_t disk_refused_writes(void) { return root_on_usb ? usb_root_refused_writes() : vblk_refused_writes(); }

#define CHUNK 0x10000u

static const struct ab_handoff *handoff(void) { return phys_to_virt(AB_HANDOFF_ADDR); }
/* The display server is the system's face: no GUI, not healthy. It counts only as the task that the
 * server itself recorded and that init started as its service; *instance tells one start of it
 * from the next. */
static bool gui_up(uint32_t *instance)
{
    int id;
    return win_server_task(&id, instance) && init_started(id, *instance);
}

/* "update fetch": copy a file that the host offers through QEMU's fw_cfg (-fw_cfg name=opt/c3os/<name>,file=...)
 * into the data partition. Stands in for a download; the file is not trusted until "update apply" checks it. */
#define FW_SEL (FWCFG_BASE + 0x08)
#define FW_DATA (FWCFG_BASE + 0x00)
#define FW_DMA (FWCFG_BASE + 0x10)
struct fw_dma { uint32_t control, length; uint64_t address; } __attribute__((packed, aligned(16)));

static int fw_dma(uint32_t control, void *data, uint32_t len)
{
    static struct fw_dma d;
    d.control = __builtin_bswap32(control);
    d.length = __builtin_bswap32(len);
    d.address = __builtin_bswap64(virt_to_phys(data));
    __sync_synchronize();
    uint64_t a = virt_to_phys(&d);
    mmio_write32(FW_DMA, __builtin_bswap32((uint32_t)(a >> 32)));
    mmio_write32(FW_DMA + 4, __builtin_bswap32((uint32_t)a));
    for (int i = 0; i < 1000000; i++) {
        __sync_synchronize();
        uint32_t c = __builtin_bswap32(((volatile struct fw_dma *)&d)->control);
        if (c & 1) return -1;
        if (!c) return 0;
    }
    return -1;
}

static int fetch(const char *name, const char *path)
{
    char want[56];
    struct { uint32_t size; uint16_t select, reserved; char name[56]; } e;
    uint32_t count, size = 0;
    int sel = -1;
    ksnprintf(want, sizeof(want), "opt/c3os/%s", name);
    static struct rmutex lock = RMUTEX_INIT;
    rmutex_lock(&lock);
    mmio_write16(FW_SEL, __builtin_bswap16(0x19));
    for (int i = 0; i < 4; i++) ((uint8_t *)&count)[i] = mmio_read8(FW_DATA);
    count = __builtin_bswap32(count);
    for (uint32_t i = 0; i < count && i < 256; i++) {
        for (unsigned k = 0; k < sizeof(e); k++) ((uint8_t *)&e)[k] = mmio_read8(FW_DATA);
        if (!strcmp(e.name, want)) { sel = __builtin_bswap16(e.select); size = __builtin_bswap32(e.size); }
    }
    uint8_t *buf = sel < 0 ? NULL : kmalloc(CHUNK);
    int fd = buf ? vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC) : -1, ret = -1;
    if (sel < 0) printf("update: the host offers no file named %s\n", want);
    else if (fd < 0) printf("update: cannot create %s\n", path);
    else {
        ret = 0;
        for (uint32_t off = 0; off < size && !ret; ) {
            uint32_t n = size - off < CHUNK ? size - off : CHUNK;
            /* the first transfer selects the item; later ones continue where it stopped */
            if (fw_dma(off ? 2 : ((uint32_t)sel << 16) | 8 | 2, buf, n) || vfs_write(fd, buf, n) != (int)n) ret = -1;
            off += n;
        }
        if (ret) printf("update: copy to %s failed\n", path);
        else printf("update: %u bytes copied to %s\n", (unsigned)size, path);
    }
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
    rmutex_unlock(&lock);
    return ret;
}

const struct update_port update_port = {
    .read = disk_read,
    .sys_write = disk_sys_write,
    .protect_system = disk_protect_system,
    .lock_readonly = disk_lock_readonly,
    .refused_writes = disk_refused_writes,
    .handoff = handoff,
    .healthy = gui_up,
    .fetch = fetch,
};
