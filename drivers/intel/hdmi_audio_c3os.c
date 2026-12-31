/* HDMI sound on the Intel GPU: glue between the core (hdmi_audio.c), PCI and the sound driver (include/igd_audio.h).
 * Built with IGD_AUDIO=1 (on in a PC image), with or without the display driver (IGD=1): it uses nothing of it.
 *
 * It writes no PCI configuration: BAR0 is read, not sized, and mapped. Nothing here gives the GPU an address
 * of memory, so VT-d does not matter to it. Nothing runs at boot: the first call comes from the sound driver or
 * from the command hdmiaudio. On a machine without this GPU every call fails without a word.
 */
#include <string.h>
#include "c3os.h"
#include "c3os_syscall.h"
#include "kernel.h"
#include "ksync.h"
#include "hal.h"
#include "pci.h"
#include "hdmi_audio.h"
#include "intel_gpu.h"

#if defined(IGD_DUMP) && IGD_DUMP
#error "hdmi_audio_c3os.c writes the GPU: a register dump build (IGD_DUMP=1) must not contain it"
#endif

#define PCI_COMMAND             0x04
#define   PCI_COMMAND_MEMORY    (1u << 1)
#define PCI_BAR0                0x10
#define PCI_CAP_PM              0x01
#define BAR0_SIZE               (16u << 20)

static struct rmutex lock = RMUTEX_INIT;
static struct iaudio gpu;
static uintptr_t mmio;

static uint32_t rd(uint32_t reg) { return mmio_read32(mmio + reg); }
static void wr(uint32_t reg, uint32_t v) { mmio_write32(mmio + reg, v); }
static uint32_t time_ms(void) { return (uint32_t)(platform_time_us() / 1000); }

/* Map the registers of the one GPU this was written for. Configuration reads only. */
static int attach(void)
{
    if (mmio) return 0;
    const struct pci_dev *d = pci_at(0, 2, 0);
    if (!d || d->class != 0x03 || d->vendor != 0x8086 || d->device != 0x4c8b) return -C3_ENODEV;
    unsigned pm = pci_find_cap(d, PCI_CAP_PM, 0);
    uint32_t lo = pci_cfg_r32(d, PCI_BAR0), hi = pci_cfg_r32(d, PCI_BAR0 + 4);
    uint64_t bar = (uint64_t)hi << 32 | (lo & ~15u);
    if (!(pci_cfg_r16(d, PCI_COMMAND) & PCI_COMMAND_MEMORY) || (pm && (pci_cfg_r16(d, pm + 4) & 3)) || (lo & 1) || !bar) {
        static bool said;
        if (!said) kprintf("[igd-audio] the GPU is not in a state to be used\n");
        said = true;
        return -C3_ENODEV;
    }
    void *map = pci_map_firmware_bar(d, 0, BAR0_SIZE);
    if (!map) return -C3_ENODEV;
    gpu.host = (struct iaudio_host){ .rd = rd, .wr = wr, .delay_us = platform_delay_us, .sleep_ms = task_sleep,
                                     .time_ms = time_ms };
    __atomic_store_n(&mmio, (uintptr_t)map, __ATOMIC_RELEASE);     /* last: audio_connected() takes no lock */
    return 0;
}

static int audio_connected(void)
{
    if (!mmio) {
        rmutex_lock(&lock);
        int err = attach();
        rmutex_unlock(&lock);
        if (err) return err;
    }
    return iaudio_connected(&gpu);              /* reads only: needs no lock */
}

static int audio_info(struct igd_audio_info *out)
{
    rmutex_lock(&lock);
    int err = attach();
    if (!err) err = iaudio_info(&gpu, out);
    rmutex_unlock(&lock);
    return err;
}

static int audio_enable(uint32_t rate_hz)
{
    rmutex_lock(&lock);
    int err = attach();
    if (!err) err = iaudio_enable(&gpu, rate_hz);
    rmutex_unlock(&lock);
    return err;
}

static void audio_disable(void)
{
    rmutex_lock(&lock);
    if (mmio) iaudio_disable(&gpu);
    rmutex_unlock(&lock);
}

/* The sound driver's stop hook calls this before a kexec: no lock, no sleep */
static void audio_halt(void)
{
    if (mmio) iaudio_halt(&gpu);
}

const struct igd_audio_ops intel_audio_ops = {
    .connected = audio_connected, .info = audio_info, .enable = audio_enable, .disable = audio_disable,
    .halt = audio_halt,
};

/* What the monitor said, to the log */
static void log_info(const struct igd_audio_info *i)
{
    kprintf("[igd-audio] monitor: DDI %c, transcoder %c, ELD %u bytes\n", 'A' + i->port, 'A' + i->pipe, i->eld_len);
    for (unsigned at = 0; at < i->eld_len; at += 16) {
        kprintf("[igd-audio]   eld %02x:", at);
        for (unsigned k = at; k < at + 16 && k < i->eld_len; k++) kprintf(" %02x", i->eld[k]);
        kprintf("\n");
    }
    unsigned mnl = i->eld[4] & 0x1f, count = i->eld[5] >> 4;
    char name[32] = "";                                 /* the kernel's printf has no precision for strings */
    for (unsigned k = 0; k < mnl && 20 + k < i->eld_len; k++) name[k] = (char)i->eld[20 + k];
    kprintf("[igd-audio]   name \"%s\", speakers 0x%02x\n", name, i->eld[7]);
    for (unsigned n = 0; n < count && 20 + mnl + 3 * n + 3 <= i->eld_len; n++) {
        const uint8_t *s = &i->eld[20 + mnl + 3 * n];
        kprintf("[igd-audio]   format %u: coding %u, %u channels, rates 0x%02x, sizes 0x%02x\n", n, s[0] >> 3 & 0xf,
                (s[0] & 7) + 1, s[1], s[2]);
    }
}

/* Reads registers only */
APP_DEFINE(hdmiaudio, "", "HDMI sound of the Intel GPU: show its state (reads only)", CMD_ROOT, 0)
{
    if (argc != 1) { printf("usage: hdmiaudio\n"); return 2; }
    struct igd_audio_info last = { 0 };
    bool on = false;
    rmutex_lock(&lock);
    int err = attach();
    if (!err) {
        iaudio_dump(&gpu);
        err = iaudio_check(&gpu);
        printf("hdmiaudio: monitor connected: %d (1 yes, 0 no, negative not known)\n", iaudio_connected(&gpu));
        if (gpu.cached && !gpu.cached_err) last = gpu.info;
        on = gpu.on;
    }
    rmutex_unlock(&lock);
    if (last.eld_len) log_info(&last);
    printf("hdmiaudio: %s, sound %s (%d); the kernel log has the details\n", err ? "refused" : "ok",
           on ? "on" : "off", err);
    return err ? 1 : 0;
}
