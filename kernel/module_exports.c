/* The kernel functions a driver module may use (docs/drivers/driver-modules.md). Nothing else can be reached from a module:
 * one that needs a name that is not here is refused.
 *
 * This file is also the interface itself: its preprocessed text, with every header it includes, is hashed into
 * kmod_interface. A module carries the hash it was built against and is loaded only by a kernel with the same one,
 * so a changed structure or constant can never be read with the old layout. */
#include "kernel.h"
#include "bluetooth.h"
#include "bootfb.h"
#include "bt_bcm.h"
#include "c3os.h"
#include "display.h"
#include "driver.h"
#include "firmware.h"
#include "gpu.h"
#include "gpu_abi.h"
#include "hal.h"
#include "hidinput.h"
#include "hidmap.h"
#include "igd_audio.h"
#include "igd_guard.h"
#include "iommu.h"
#include "kmod.h"
#include "monocypher.h"
#include "mm.h"
#include "netdev.h"
#include "page.h"
#include "pci.h"
#include "proc.h"
#include "settings.h"
#include "snddev.h"
#include "usb/usb.h"
#include "vfs.h"
#include "vinput.h"
#include "virtio.h"
#include "wifi_service.h"
#include "arch.h"
#include "c3os_syscall.h"
#include <string.h>

#define EXPORTS(X) \
    X(kmalloc_owner) X(kfree) X(crypto_wipe) X(kprintf) X(ksnprintf) X(memcpy) X(memset) X(strcmp) X(strlcpy) X(millis) X(sched_ticks) X(task_sleep) \
    X(platform_delay_us) X(platform_time_us) \
    X(kernel_lock_task) X(kernel_unlock) /* arch_irq_save(), arch_irq_restore() */ \
    X(task_create) X(task_mark_essential) X(sem_init) X(sem_post) X(sem_wait_timeout) X(rmutex_lock) X(rmutex_unlock) \
    X(memcmp) X(random_bytes) \
    X(virtio_begin) X(virtio_cfg_r8) X(virtio_cfg_r16) X(virtio_cfg_r32) X(virtio_cfg_w8) X(virtio_find) X(virtio_irq_ack) X(virtio_irq_request) X(virtio_queue) \
    X(virtio_ready) X(virtq_add) X(virtq_kick) X(virtq_take) \
    X(dma_alloc) X(dma_free) X(iommu_translation) X(pci_cfg_r16) X(pci_cfg_w16) X(pci_count) X(pci_enable_memory) \
    X(pci_find) X(pci_find_cap) X(pci_get) X(pci_irq_request) X(pci_map_bar) X(pci_msi_request) X(pci_set_master) \
    X(pci_set_stop) X(pci_cfg_r32) X(pci_cfg_w32) \
    X(setting_get_int) X(setting_set_int) X(settings_flush) \
    X(vfs_close) X(vfs_fsync) X(vfs_load) X(vfs_open) X(vfs_remove) X(vfs_stat) X(vfs_sync) X(vfs_write) X(firmware_load) \
    X(netdev_register) X(netdev_unregister) X(netdev_rx) X(netdev_set_link) X(netdev_ipv4) \
    X(input_add) X(input_event) X(input_moved) X(input_interrupt) \
    X(hidinput_keyboard) X(hidinput_keyboard_map) X(hidinput_trackpad) X(hidinput_keyboards_change) X(hidinput_mouse) X(hidinput_trackpads_change) X(hidinput_apple_keyboards_change) X(hidinput_fn_keys) X(hid_parse) X(hid_decode) \
    X(usb_buf_alloc) X(usb_buf_release) X(usb_bulk) X(usb_class_add) X(usb_clear_halt) X(usb_control) \
    X(usb_intr_start) X(usb_lock) X(usb_set_interface) X(usb_unlock) \
    X(bluetooth_add) X(bluetooth_remove) X(bluetooth_rx) \
    X(memmove) X(wifi_service_add) X(wifi_service_remove) X(wifi_service_rx) X(wifi_service_report)
/* For the sound drivers: the kernel has these only in a build with sound (AUDIO=1) */
#define SOUND_EXPORTS(X) \
    X(igd_audio_connected) X(igd_audio_info) X(igd_audio_enable) X(igd_audio_disable) X(igd_audio_halt) \
    X(snddev_register) X(snddev_wake)

/* For a GPU driver: only in a build that has one as a module (docs/drivers/gpu-driver-module.md gives the reason for each).
 * Every module of such a kernel can use them. */
#define GPU_EXPORTS(X) \
    X(gpu_register) X(gpu_driver_is_lost) X(gpu_page_alloc) X(gpu_page_free) X(gpu_from_user) X(gpu_to_user) \
    X(gpu_file_composer) X(gpu_bo_add) X(gpu_bo_get) X(gpu_bo_put) X(gpu_bo_set_cache) \
    X(gpu_queue_busy) X(gpu_queue_drain) X(gpu_queue_push) X(gpu_fence_hold) X(gpu_fence_new) X(gpu_fence_publish) X(gpu_fence_signal) \
    X(gpu_fence_signals) X(gpu_fence_wait_deps) X(gpu_fence_waits_for) \
    X(display_native_register) X(display_native_is_lost) X(display_copy_rects) X(screen_alloc) \
    X(platform_boot_fb) X(mm_flush_dcache) \
    X(commands_register) X(printf) X(atoi) X(task_kill_pending) \
    X(pci_at) X(pci_map_firmware_bar) X(platform_ram_top) X(page_stats) \
    X(rmutex_trylock) X(sem_take)
#define GPU_GUARD_EXPORTS(X) \
    X(igd_guard_step) X(igd_guard_arm) X(igd_guard_disarm) X(igd_guard_flush) X(igd_guard_gpu_unsafe) \
    X(igd_guard_last_resort) X(igd_guard_notify) X(igd_guard_quiesce) X(igd_guard_release) X(igd_guard_restart) \
    X(igd_guard_screen) X(igd_guard_watch) X(igd_guard_caller_is_root)

static const struct { const char *name; const void *at; } exports[] = {
#define X(f) { #f, (const void *)&f },
    EXPORTS(X)
#ifdef CONFIG_AUDIO
    SOUND_EXPORTS(X)
#endif
#ifdef CONFIG_INTEL_GPU
    GPU_EXPORTS(X)
#ifdef IGD_GUARD
    GPU_GUARD_EXPORTS(X)
#endif
#if defined(CONFIG_IGD_AUDIO) && defined(CONFIG_AUDIO)
    X(igd_audio_register)
#endif
#endif
#undef X
    { "x86_kernel_phys", &x86_kernel_phys },
};

/* The address of an exported name, 0: there is none */
uint64_t module_symbol(const char *name)
{
    for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); i++)
        if (!strcmp(exports[i].name, name)) return (uint64_t)(uintptr_t)exports[i].at;
    return 0;
}
