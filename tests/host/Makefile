# Host-side tests: driver logic that needs no hardware, run on the build machine.
#   make -C tests/host               build and run every test
#   make -C tests/host check-kernel  compile the driver files that no platform builds yet
ROOT  := ../..
OUT   ?= $(ROOT)/build-hosttests
include $(ROOT)/tools/hostsdk.mk
HOSTCC ?= cc
HOSTCFLAGS := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -I$(ROOT)/sdk/include -I$(ROOT)/include
# display_open() refers to its backends weakly; the macOS linker wants to be told that they may be missing
ifeq ($(shell uname),Darwin)
HOSTCFLAGS += -Wl,-undefined,dynamic_lookup
endif

all: run

BT_SRCS := $(wildcard $(ROOT)/lib/bt/*.c) $(ROOT)/lib/aes.c $(ROOT)/lib/hidmap.c
BT_HDRS := $(wildcard $(ROOT)/lib/bt/*.h) $(ROOT)/include/bt.h $(ROOT)/include/hidmap.h $(ROOT)/include/bt_hci.h $(ROOT)/include/bt_bcm.h
$(OUT)/bt_crypto_test: bt_crypto_test.c test.h $(ROOT)/lib/bt/crypto.c $(ROOT)/lib/bt/crypto.h $(ROOT)/lib/aes.c
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) bt_crypto_test.c $(ROOT)/lib/bt/crypto.c $(ROOT)/lib/aes.c -o $@

$(OUT)/usb_bt_test: usb_bt_test.c test.h stubs/usbbt/kernel.h $(ROOT)/drivers/usb/usb_bt.c $(ROOT)/drivers/usb/usb.h $(ROOT)/include/bluetooth.h $(ROOT)/include/driver.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/usbbt $(HOSTCFLAGS) -DC3_MODULE -I$(ROOT)/drivers/usb usb_bt_test.c $(ROOT)/drivers/usb/usb_bt.c -o $@

HID_MOUSE := $(ROOT)/drivers/usb/usb_hid_mouse.c $(ROOT)/lib/hidmap.c
$(OUT)/usb_hid_mouse_test: usb_hid_mouse_test.c test.h $(HID_MOUSE) $(ROOT)/drivers/usb/usb_hid_mouse.h $(ROOT)/include/hidmap.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb usb_hid_mouse_test.c $(HID_MOUSE) -o $@

HID_APPLE := $(ROOT)/drivers/usb/usb_hid_apple.c $(ROOT)/drivers/usb/usb_hid_apple.h
$(OUT)/usb_hid_apple_test: usb_hid_apple_test.c test.h $(HID_APPLE)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb usb_hid_apple_test.c $(ROOT)/drivers/usb/usb_hid_apple.c -o $@

MT7601U := $(ROOT)/drivers/usb/usb_mt7601u_frame.c $(ROOT)/drivers/usb/usb_mt7601u.h
$(OUT)/mt7601u_test: mt7601u_test.c test.h $(MT7601U) $(ROOT)/third_party/firmware/mt7601u.bin
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb mt7601u_test.c $(ROOT)/drivers/usb/usb_mt7601u_frame.c -o $@

CDC_ECM := $(ROOT)/drivers/usb/usb_cdc_ecm_desc.c $(ROOT)/drivers/usb/usb_cdc_ecm.h $(ROOT)/drivers/usb/usb.h
$(OUT)/cdc_ecm_test: cdc_ecm_test.c test.h $(CDC_ECM)
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb cdc_ecm_test.c $(ROOT)/drivers/usb/usb_cdc_ecm_desc.c -o $@
BWFM := $(ROOT)/drivers/wifi/bwfm_chip.c $(ROOT)/drivers/wifi/bwfm_msg.c $(ROOT)/drivers/wifi/bwfm.h
$(OUT)/bwfm_test: bwfm_test.c test.h $(BWFM) $(ROOT)/include/wifi_drv.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/wifi bwfm_test.c $(ROOT)/drivers/wifi/bwfm_chip.c $(ROOT)/drivers/wifi/bwfm_msg.c -o $@

WIFI_SRCS := $(wildcard $(ROOT)/lib/wifi/*.c) $(ROOT)/lib/aes.c
$(OUT)/wifi_test: wifi_test.c test.h $(WIFI_SRCS) $(wildcard $(ROOT)/lib/wifi/*.h) $(ROOT)/include/wifi.h $(ROOT)/include/wifi_drv.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) wifi_test.c $(WIFI_SRCS) -o $@

$(OUT)/bt_test: bt_test.c bt_sim.c bt_sim.h test.h $(BT_SRCS) $(BT_HDRS)
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) bt_test.c bt_sim.c $(BT_SRCS) -o $@

$(OUT)/display_test: display_test.c test.h $(ROOT)/drivers/display_core.c $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) display_test.c $(ROOT)/drivers/display_core.c -o $@

$(OUT)/cmos_time_test: cmos_time_test.c test.h $(ROOT)/soc/qemu-pc/cmos_time.c $(ROOT)/soc/qemu-pc/cmos_time.h \
                       $(ROOT)/include/clock.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-pc cmos_time_test.c $(ROOT)/soc/qemu-pc/cmos_time.c -o $@

RENDER_SRCS := $(ROOT)/drivers/intel/ppgtt.c $(ROOT)/drivers/intel/ggtt_range.c $(ROOT)/drivers/intel/render.c $(ROOT)/drivers/intel/turns.c \
               $(ROOT)/drivers/intel/query.c $(ROOT)/drivers/intel/context.c $(ROOT)/drivers/intel/execbuf.c $(ROOT)/drivers/intel/lrc.c $(ROOT)/drivers/intel/gt.c $(ROOT)/drivers/intel/chip.c
$(OUT)/render_test: render_test.c test.h $(RENDER_SRCS) $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/include/gpu.h \
                    $(ROOT)/sdk/include/gpu_abi.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel render_test.c $(RENDER_SRCS) -o $@

$(OUT)/acpi_ec_test: acpi_ec_test.c test.h $(ROOT)/soc/qemu-pc/acpi_ec.c $(ROOT)/soc/qemu-pc/acpi_ec_scan.c $(ROOT)/soc/qemu-pc/acpi_ec.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-pc acpi_ec_test.c $(ROOT)/soc/qemu-pc/acpi_ec.c $(ROOT)/soc/qemu-pc/acpi_ec_scan.c -o $@

$(OUT)/smc_test: smc_test.c test.h $(ROOT)/drivers/apple/smc.c $(ROOT)/drivers/apple/smc.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/apple smc_test.c $(ROOT)/drivers/apple/smc.c -o $@

$(OUT)/hwp_test: hwp_test.c test.h $(ROOT)/soc/qemu-pc/hwp.c $(ROOT)/soc/qemu-pc/hwp.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-pc hwp_test.c $(ROOT)/soc/qemu-pc/hwp.c -o $@

$(OUT)/pstate_test: pstate_test.c test.h $(ROOT)/soc/qemu-pc/pstate.c $(ROOT)/soc/qemu-pc/pstate.h $(ROOT)/include/cpupolicy.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-pc pstate_test.c $(ROOT)/soc/qemu-pc/pstate.c -o $@

$(OUT)/cstate_test: cstate_test.c test.h $(ROOT)/soc/qemu-pc/cstate.c $(ROOT)/soc/qemu-pc/cstate.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-pc cstate_test.c $(ROOT)/soc/qemu-pc/cstate.c -o $@

$(OUT)/cpupolicy_test: cpupolicy_test.c test.h $(ROOT)/kernel/cpupolicy.c $(ROOT)/include/cpupolicy.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) cpupolicy_test.c $(ROOT)/kernel/cpupolicy.c -o $@

$(OUT)/usb_retry_test: usb_retry_test.c test.h $(ROOT)/drivers/usb/retry.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb usb_retry_test.c -o $@

$(OUT)/usb_medium_test: usb_medium_test.c test.h $(ROOT)/drivers/usb/medium.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb usb_medium_test.c -o $@

$(OUT)/usb_ring_test: usb_ring_test.c test.h $(ROOT)/drivers/usb/ring.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/usb usb_ring_test.c -o $@

$(OUT)/dmar_test: dmar_test.c test.h $(ROOT)/soc/qemu-pc/dmar_tables.c $(ROOT)/soc/qemu-pc/acpi_tables.c \
                  $(ROOT)/soc/qemu-pc/dmar_tables.h $(ROOT)/soc/qemu-pc/acpi_tables.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -DCONFIG_IOMMU_QUERY -I$(ROOT)/soc/qemu-pc dmar_test.c $(ROOT)/soc/qemu-pc/dmar_tables.c \
	    $(ROOT)/soc/qemu-pc/acpi_tables.c -o $@

EXECLISTS_SRCS := $(ROOT)/drivers/intel/execlists.c $(ROOT)/drivers/intel/ggtt.c $(ROOT)/drivers/intel/privtest.c $(ROOT)/drivers/intel/testbatch.c $(ROOT)/drivers/intel/hangtest.c $(ROOT)/drivers/intel/isotest.c $(ROOT)/drivers/intel/spectest.c $(ROOT)/drivers/intel/denytest.c $(ROOT)/drivers/intel/ppgtt.c $(ROOT)/drivers/intel/lrc.c $(ROOT)/drivers/intel/gt.c $(ROOT)/drivers/intel/clock.c
$(OUT)/execlists_test: execlists_test.c test.h $(EXECLISTS_SRCS) $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/include/gpu.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel execlists_test.c $(EXECLISTS_SRCS) -o $@

$(OUT)/gpu_desktop_test: gpu_desktop_test.c test.h $(ROOT)/include/gpu_desktop.h $(ROOT)/include/compose_gate.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) gpu_desktop_test.c -o $@

GPUQ_SRCS := gpu_queue_test.c $(ROOT)/proc/gpu_queue.c $(ROOT)/proc/gpu_sched.c
$(OUT)/gpu_queue_test: $(GPUQ_SRCS) test.h $(wildcard stubs/gpuq/*.h) $(ROOT)/proc/gpu_core.h $(ROOT)/proc/gpu_sched.h \
                       $(ROOT)/include/gpu.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/gpuq $(HOSTCFLAGS) -I$(ROOT)/proc $(GPUQ_SRCS) -o $@

$(OUT)/turns_test: turns_test.c test.h $(ROOT)/drivers/intel/turns.c $(ROOT)/drivers/intel/turns.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel turns_test.c $(ROOT)/drivers/intel/turns.c -o $@

# Not a test: the choice of a global GTT range, run on a table dumped on a real machine
$(OUT)/ggtt_check: ggtt_check.c $(EXECLISTS_SRCS) $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/include/gpu.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel ggtt_check.c $(EXECLISTS_SRCS) -o $@

GUARD_SRCS := render_guard_test.c $(ROOT)/drivers/intel/render_guard.c $(ROOT)/drivers/intel/igd_guard.c
$(OUT)/render_guard_test: $(GUARD_SRCS) test.h stubs/glue/kernel.h $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/include/igd_guard.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_GUARD=1 $(GUARD_SRCS) -o $@
# and as a test kernel is built
$(OUT)/render_guard_test_restart: $(GUARD_SRCS) test.h stubs/glue/kernel.h $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/include/igd_guard.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_GUARD=1 -DIGD_LOST_RESTART=1 $(GUARD_SRCS) -o $@

$(OUT)/gopmode_test: gopmode_test.c test.h $(ROOT)/arch/x86_64/gopmode.c $(ROOT)/arch/x86_64/gopmode.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/arch/x86_64 gopmode_test.c $(ROOT)/arch/x86_64/gopmode.c -o $@

$(OUT)/bootpath_test: bootpath_test.c test.h $(ROOT)/arch/x86_64/bootpath.c $(wildcard $(ROOT)/arch/x86_64/boot*.h)
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/arch/x86_64 -I$(ROOT)/soc/qemu-pc bootpath_test.c $(ROOT)/arch/x86_64/bootpath.c -o $@

$(OUT)/ramrange_test: ramrange_test.c test.h $(ROOT)/arch/x86_64/ramrange.c $(ROOT)/arch/x86_64/ramrange.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/arch/x86_64 ramrange_test.c $(ROOT)/arch/x86_64/ramrange.c -o $@

# The page pool on made-up memory maps of up to 300 GB. No sanitizers: they cannot follow that much address space.
$(OUT)/page_test: page_test.c test.h $(wildcard pagestub/*.h) $(ROOT)/proc/page.c $(ROOT)/include/page.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Ipagestub $(filter-out -fsanitize=%,$(HOSTCFLAGS)) -O2 page_test.c -o $@

$(OUT)/test_handoff: test_handoff.c $(ROOT)/gui/handoff_match.c $(ROOT)/gui/handoff_match.h $(ROOT)/sdk/include/handoff.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui test_handoff.c $(ROOT)/gui/handoff_match.c -o $@

$(OUT)/notify_test: notify_test.c test.h $(ROOT)/gui/notify_core.c $(ROOT)/gui/notify_core.h $(ROOT)/sdk/include/notify.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui notify_test.c $(ROOT)/gui/notify_core.c -o $@

$(OUT)/fullscreen_test: fullscreen_test.c test.h $(ROOT)/gui/fullscreen.c $(ROOT)/gui/fullscreen.h \
                        $(ROOT)/sdk/include/gfx.h $(ROOT)/sdk/include/icons.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui fullscreen_test.c $(ROOT)/gui/fullscreen.c -o $@

$(OUT)/pointer_accel_test: pointer_accel_test.c test.h $(ROOT)/gui/pointer.c $(ROOT)/include/pointer.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) pointer_accel_test.c $(ROOT)/gui/pointer.c -o $@

$(OUT)/rowspan_test: rowspan_test.c test.h $(ROOT)/gui/rowspan.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui rowspan_test.c -o $@

$(OUT)/screencopy_test: screencopy_test.c test.h $(ROOT)/gui/screencopy.c $(ROOT)/gui/screencopy.h $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui screencopy_test.c $(ROOT)/gui/screencopy.c -o $@

$(OUT)/gpuwin_test: gpuwin_test.c test.h $(ROOT)/gui/gpuwin.c $(ROOT)/gui/gpuwin.h $(ROOT)/include/gpu.h $(ROOT)/sdk/include/win.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui gpuwin_test.c $(ROOT)/gui/gpuwin.c -o $@

$(OUT)/frameshown_test: frameshown_test.c test.h $(ROOT)/gui/frameshown.c $(ROOT)/gui/frameshown.h $(ROOT)/sdk/include/win.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/gui frameshown_test.c $(ROOT)/gui/frameshown.c -o $@

# Who may compose, as a release decides it and with COMPOSER_ROOT=1 (include/compose_gate.h)
$(OUT)/compose_gate_test: compose_gate_test.c test.h $(ROOT)/include/compose_gate.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) compose_gate_test.c -o $@

$(OUT)/compose_gate_root_test: compose_gate_test.c test.h $(ROOT)/include/compose_gate.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -DCOMPOSER_ROOT compose_gate_test.c -o $@

$(OUT)/restrict_test: restrict_test.c test.h $(ROOT)/proc/restrict.c $(ROOT)/include/restrict.h \
                     $(ROOT)/sdk/include/c3os_syscall.h $(ROOT)/sdk/include/share.h $(ROOT)/sdk/include/confine.h $(ROOT)/sdk/audio/dsp_core.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/sdk/audio restrict_test.c $(ROOT)/proc/restrict.c -o $@

$(OUT)/devmark_test: devmark_test.c test.h $(ROOT)/proc/devmark_path.c $(ROOT)/include/devmark.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) devmark_test.c $(ROOT)/proc/devmark_path.c -o $@

$(OUT)/keyapp_rules_test: keyapp_rules_test.c test.h $(ROOT)/lib/keyapp_rules.c $(ROOT)/sdk/lib/utf8.c $(ROOT)/sdk/include/keyapp.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) keyapp_rules_test.c $(ROOT)/lib/keyapp_rules.c $(ROOT)/sdk/lib/utf8.c -o $@

$(OUT)/helper_test: helper_test.c test.h $(ROOT)/proc/helper.c $(ROOT)/include/helper.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) helper_test.c $(ROOT)/proc/helper.c -o $@

$(OUT)/rootdisk_test: rootdisk_test.c test.h $(ROOT)/lib/rootdisk.c $(ROOT)/include/rootdisk.h $(ROOT)/include/ab.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-virt -Ishim/arch rootdisk_test.c $(ROOT)/lib/rootdisk.c -o $@

$(OUT)/diskguard_test: diskguard_test.c ntfs_img.h test.h $(ROOT)/lib/diskguard.c $(ROOT)/lib/diskscan.c \
                       $(ROOT)/include/diskguard.h $(ROOT)/lib/gpt.c $(ROOT)/sdk/lib/utf8.c $(ROOT)/include/gpt.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) diskguard_test.c $(ROOT)/lib/diskguard.c $(ROOT)/lib/diskscan.c $(ROOT)/lib/gpt.c $(ROOT)/sdk/lib/utf8.c -o $@

$(OUT)/gpt_test: gpt_test.c test.h $(ROOT)/lib/gpt.c $(ROOT)/sdk/lib/utf8.c $(ROOT)/include/gpt.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) gpt_test.c $(ROOT)/lib/gpt.c $(ROOT)/sdk/lib/utf8.c -o $@

$(OUT)/privacy_test: privacy_test.c test.h privstub/kernel.h $(ROOT)/kernel/privacy.c $(ROOT)/include/privacy.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Iprivstub -I. $(HOSTCFLAGS) privacy_test.c $(ROOT)/kernel/privacy.c -pthread -o $@

FAT_SRCS := $(ROOT)/fs/fatvol.c $(ROOT)/lib/fatread.c       # the driver's FAT32 volumes

# The SenFS driver and library on a disk in memory. vfs.h is copied so that its "kernel.h" is the stand-in.
$(OUT)/fsd_create_test: test_fsd_create.c test.h $(wildcard fsstub/*.h) $(ROOT)/fs/senfs_drv.c $(ROOT)/fs/fsdrv.h \
                        $(ROOT)/include/vfs.h $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)/fsinc
	cp $(ROOT)/include/vfs.h $(OUT)/fsinc/vfs.h
	$(HOSTCC) -Ifsstub -I$(OUT)/fsinc -I. -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_fsd_create.c $(ROOT)/fs/senfs_drv.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

$(OUT)/senfs_times_test: test_senfs_times.c test.h $(wildcard fsstub/*.h) $(ROOT)/fs/senfs_drv.c $(ROOT)/fs/fsdrv.h \
                         $(ROOT)/include/vfs.h $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)/fsinc
	cp $(ROOT)/include/vfs.h $(OUT)/fsinc/vfs.h
	$(HOSTCC) -Ifsstub -I$(OUT)/fsinc -I. -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_senfs_times.c $(ROOT)/fs/senfs_drv.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

# The VFS and the SenFS driver with the kernel's own headers; vfsstub/ stands in for the CPU and the rest
$(OUT)/fsync_dir_test: test_fsync_dir.c test.h vfsstub/arch.h vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c \
                       $(ROOT)/fs/fsdrv.h $(ROOT)/include/vfs.h $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)
	$(HOSTCC) -Ivfsstub -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_fsync_dir.c vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

$(OUT)/fifo_test: test_fifo.c test.h vfsstub/arch.h vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c \
                  $(ROOT)/fs/fsdrv.h $(ROOT)/include/vfs.h $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)
	$(HOSTCC) -Ivfsstub -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_fifo.c vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

$(OUT)/usb_stall_test: test_usb_stall.c test.h vfsstub/arch.h vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c \
                       $(ROOT)/fs/fsdrv.h $(ROOT)/include/vfs.h $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)
	$(HOSTCC) -Ivfsstub -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_usb_stall.c vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

# Delayed writes of the same driver (fs/fsd_wb.h), with a cache that stands in for the page cache.
$(OUT)/fsd_wb_test: test_fsd_wb.c test.h $(wildcard fsstub/*.h) $(ROOT)/fs/senfs_drv.c $(ROOT)/fs/fsdrv.h \
                    $(ROOT)/fs/fsd_wb.h $(ROOT)/include/vfs.h \
                    $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)/fsinc
	cp $(ROOT)/include/vfs.h $(OUT)/fsinc/vfs.h
	$(HOSTCC) -Ifsstub -I$(OUT)/fsinc -I. -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_fsd_wb.c $(ROOT)/fs/senfs_drv.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

# Write-back of the page cache, against a driver and a page pool of the test's own. The headers that include
# "kernel.h" are copied, so that it is the stand-in.
$(OUT)/writeback_test: test_writeback.c test.h $(wildcard wbstub/*.h) $(ROOT)/fs/pagecache.c $(ROOT)/fs/fsdrv.h \
                       $(ROOT)/fs/fsd_wb.h $(ROOT)/include/vfs.h $(ROOT)/include/pagecache.h $(ROOT)/include/page.h
	@mkdir -p $(OUT)/wbinc
	cp $(ROOT)/include/vfs.h $(ROOT)/include/pagecache.h $(ROOT)/include/page.h $(OUT)/wbinc/
	$(HOSTCC) -Iwbstub -I$(OUT)/wbinc -I. -I$(ROOT)/fs $(filter-out -I$(ROOT)/include -I$(ROOT)/sdk/include,$(HOSTCFLAGS)) -DC3_TESTS \
	    test_writeback.c $(ROOT)/fs/pagecache.c -o $@

$(OUT)/igd_test: igd_test.c test.h $(ROOT)/drivers/intel/igd.c $(ROOT)/drivers/display_core.c \

# The VFS with the SenFS driver, whose two time calls are renamed away so that the test's own record them
$(OUT)/utimens_test: test_utimens.c test.h vfsstub/arch.h vfsstub/stubs.c $(ROOT)/fs/vfs.c $(ROOT)/fs/senfs_drv.c \
                     $(ROOT)/fs/fsdrv.h $(ROOT)/include/vfs.h $(wildcard $(ROOT)/senfs/src/*.c $(ROOT)/senfs/include/*.h)
	@mkdir -p $(OUT)
	$(HOSTCC) -Ivfsstub -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    -Dfsd_set_times=drv_set_times -Dfsd_fset_times=drv_fset_times -c $(ROOT)/fs/senfs_drv.c -o $(OUT)/utimens_drv.o
	$(HOSTCC) -Ivfsstub -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    -Dfsn_event=unused_fsn_event -c vfsstub/stubs.c -o $(OUT)/utimens_stubs.o
	$(HOSTCC) -Ivfsstub -I$(ROOT)/fs -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src $(HOSTCFLAGS) \
	    test_utimens.c $(OUT)/utimens_stubs.o $(OUT)/utimens_drv.o $(ROOT)/fs/vfs.c $(ROOT)/senfs/src/*.c $(FAT_SRCS) -o $@

$(OUT)/igd_test: igd_test.c test.h $(ROOT)/drivers/intel/igd.c $(ROOT)/drivers/intel/igd_gen12.c $(ROOT)/drivers/intel/ggtt.c \
                 $(ROOT)/drivers/display_core.c \
                 $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_MOCK igd_test.c $(ROOT)/drivers/intel/igd.c \
	    $(ROOT)/drivers/intel/igd_gen12.c $(ROOT)/drivers/intel/ggtt.c \
	    $(ROOT)/drivers/display_core.c -o $@

# The kernel's formatter
$(OUT)/printf_test: printf_test.c test.h stubs/printf/kernel.h $(ROOT)/sdk/lib/printf.c
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/printf $(HOSTCFLAGS) printf_test.c $(ROOT)/sdk/lib/printf.c -o $@

# The same display core with the Gen8 table instead, as the intel_gen8 module links it, against a Broadwell mock
$(OUT)/igd8_test: igd8_test.c test.h $(ROOT)/drivers/intel/igd.c $(ROOT)/drivers/intel/igd_gen8.c $(ROOT)/drivers/intel/ggtt.c \
                  $(ROOT)/drivers/display_core.c $(wildcard $(ROOT)/drivers/intel/*.h) $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_MOCK igd8_test.c $(ROOT)/drivers/intel/igd.c \
	    $(ROOT)/drivers/intel/igd_gen8.c $(ROOT)/drivers/intel/ggtt.c $(ROOT)/drivers/display_core.c -o $@

# Which table the Gen12 build picks for which id
$(OUT)/igd_gen_test: igd_gen_test.c test.h $(ROOT)/drivers/intel/igd_gen12.c $(wildcard $(ROOT)/drivers/intel/*.h)
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_MOCK igd_gen_test.c $(ROOT)/drivers/intel/igd_gen12.c -o $@

# The Intel kernel glue (the real files) against a machine where physical addresses are not pointers. Built three
# times: with the driver's bring-up switches as shipped, with page flips and the hardware cursor on, and for a
# platform that cannot tell whether DMA remapping is on.
GLUE_SRCS := glue_test.c $(ROOT)/drivers/intel/igd.c $(ROOT)/drivers/intel/igd_gen12.c $(ROOT)/drivers/intel/ggtt.c $(ROOT)/drivers/intel/igd_c3os.c $(ROOT)/drivers/video/bootfb.c \
             $(ROOT)/drivers/display_core.c $(ROOT)/drivers/iommu.c
GLUE_PARTS := -DCONFIG_IGD -DCONFIG_IGD_RENDER
GLUE_DEPS := $(GLUE_SRCS) test.h $(wildcard $(ROOT)/drivers/intel/*.h stubs/glue/*.h) $(ROOT)/sdk/include/display.h \
             $(ROOT)/include/pci.h $(ROOT)/include/bootfb.h $(ROOT)/include/iommu.h
$(OUT)/glue_test: $(GLUE_DEPS)
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel $(GLUE_PARTS) $(GLUE_SRCS) -o $@
$(OUT)/glue_test_full: $(GLUE_DEPS)
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel $(GLUE_PARTS) -DGLUE_FULL -DIGD_USE_IRQ=1 -DIGD_USE_FLIP=1 -DIGD_USE_CURSOR=1 \
	    $(GLUE_SRCS) -o $@
$(OUT)/glue_test_nohook: $(GLUE_DEPS)
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel $(GLUE_PARTS) -DGLUE_NO_HOOK $(GLUE_SRCS) -o $@

# The register dump as a dump build links it, without the driver: the registers are read-only memory, so a write
# ends the test
DUMP_SRCS := dump_test.c $(ROOT)/drivers/intel/igd_dump.c $(ROOT)/drivers/display_core.c $(ROOT)/drivers/iommu.c
$(OUT)/dump_test: $(DUMP_SRCS) test.h $(wildcard $(ROOT)/drivers/intel/*.h stubs/glue/*.h) $(ROOT)/include/pci.h \
                  $(ROOT)/include/bootfb.h $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_DUMP=1 $(DUMP_SRCS) -o $@

# The same mock machine (dump_test.c) with a Broadwell MacBook's screen
$(OUT)/dump8_test: dump8_test.c $(DUMP_SRCS) test.h $(wildcard $(ROOT)/drivers/intel/*.h stubs/glue/*.h) $(ROOT)/include/pci.h \
                   $(ROOT)/include/bootfb.h $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers/intel -DIGD_DUMP=1 dump8_test.c $(filter-out dump_test.c,$(DUMP_SRCS)) -o $@

# The Intel driver and the boot-framebuffer backend are linked only by PC platforms that hand a boot
# framebuffer over (none in this tree yet). Compile them with the kernel's flags, for both architectures,
# so that an error shows before such a platform exists. Needs both cross compilers; not part of 'run'.
KCFLAGS := -DIGD_GUARD=1 -DCONFIG_IGD -DCONFIG_IGD_RENDER -DCONFIG_IGD_AUDIO -ffreestanding -nostdlib -mgeneral-regs-only -O2 -Wall -Wextra -Wno-unused-parameter -Werror \
           -I$(ROOT)/sdk/include -I$(ROOT)/include -I$(ROOT)/include/libc -I$(ROOT)/sdk/include/libc -I$(ROOT)/drivers -I$(ROOT)/drivers/intel -c -o /dev/null
KSRCS := $(ROOT)/drivers/intel/igd.c $(ROOT)/drivers/intel/igd_gen12.c $(ROOT)/drivers/intel/igd_gen8.c $(ROOT)/drivers/intel/igd_c3os.c $(ROOT)/drivers/intel/igd_flipcmd.c \
         $(ROOT)/drivers/intel/ggtt.c $(ROOT)/drivers/video/bootfb.c \
         $(ROOT)/drivers/display_core.c $(ROOT)/drivers/intel/igd_dump.c $(ROOT)/drivers/iommu.c \
         $(ROOT)/drivers/intel/ppgtt.c $(ROOT)/drivers/intel/ggtt_range.c $(ROOT)/drivers/intel/render.c $(ROOT)/drivers/intel/turns.c \
               $(ROOT)/drivers/intel/query.c $(ROOT)/drivers/intel/context.c $(ROOT)/drivers/intel/execbuf.c $(ROOT)/drivers/intel/lrc.c $(ROOT)/drivers/intel/chip.c \
         $(ROOT)/drivers/intel/hdmi_audio.c $(ROOT)/drivers/intel/hdmi_audio_c3os.c $(ROOT)/drivers/intel/eld.c \
         $(ROOT)/drivers/intel/execlists.c $(ROOT)/drivers/intel/clock.c $(ROOT)/drivers/intel/render_guard.c \
         $(ROOT)/drivers/intel/igd_guard.c $(ROOT)/drivers/intel/intel_gpu.c
check-kernel:
	for f in $(KSRCS); do aarch64-elf-gcc $(KCFLAGS) -I$(ROOT)/arch/arm64 -I$(ROOT)/sdk/arch/arm64 $$f || exit 1; done
	for f in $(KSRCS); do x86_64-elf-gcc -mno-red-zone $(KCFLAGS) -I$(ROOT)/arch/x86_64 -I$(ROOT)/sdk/arch/x86_64 $$f || exit 1; done
	@echo "check-kernel: ok"

# The graphics side of HDMI sound, and the check the sound driver makes on the ELD it builds
HDMI_SRCS := hdmi_audio_test.c $(ROOT)/drivers/intel/hdmi_audio.c $(ROOT)/drivers/intel/eld.c $(ROOT)/drivers/hda_hdmi.c \
              $(ROOT)/drivers/hda_codec.c $(ROOT)/drivers/hda_out.c
$(OUT)/hdmi_audio_test: $(HDMI_SRCS) test.h $(wildcard $(ROOT)/drivers/intel/*.h $(ROOT)/drivers/hda*.h stubs/glue/*.h) \
                   $(ROOT)/include/igd_audio.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/glue $(HOSTCFLAGS) -I$(ROOT)/drivers -I$(ROOT)/drivers/intel $(HDMI_SRCS) -o $@

# The boot screen through the hand-over from the early display to a native driver
$(OUT)/splash_test: splash_test.c test.h $(ROOT)/gui/splash.c $(ROOT)/gui/splash_logo.c $(wildcard stubs/splash/*.h) $(ROOT)/include/splash.h \
                    $(ROOT)/sdk/include/display.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/splash $(HOSTCFLAGS) -I$(ROOT)/gui splash_test.c $(ROOT)/gui/splash_logo.c -o $@

# include/vfs.h pulls in the kernel's headers: a copy beside the stand-in kernel.h does not
$(OUT)/realpath_test: test_realpath.c test.h $(ROOT)/fs/realpath.c $(ROOT)/fs/realpath.h $(ROOT)/include/vfs.h
	@mkdir -p $(OUT)/vfsinc
	cp $(ROOT)/include/vfs.h $(OUT)/vfsinc/vfs.h
	$(HOSTCC) -I$(OUT)/vfsinc -Ishim $(HOSTCFLAGS) -I$(ROOT)/fs test_realpath.c $(ROOT)/fs/realpath.c -o $@

$(OUT)/sshd_keys_test: test_sshd_keys.c test.h sshdstub/kernel.h $(ROOT)/net/sshd_auth.c $(ROOT)/net/sshd_auth.h \
                        $(ROOT)/include/vfs.h $(ROOT)/include/users.h $(ROOT)/sdk/include/ssh.h $(ROOT)/include/pathbuf.h
	@mkdir -p $(OUT)/sshdinc
	cp $(ROOT)/include/pathbuf.h $(ROOT)/include/vfs.h $(ROOT)/include/users.h $(ROOT)/sdk/include/ssh.h $(ROOT)/sdk/include/sha256.h $(OUT)/sshdinc/
	$(HOSTCC) -I$(OUT)/sshdinc -Isshdstub $(HOSTCFLAGS) -I$(ROOT)/net -I$(ROOT)/sdk/third_party/monocypher \
	    test_sshd_keys.c $(ROOT)/net/sshd_auth.c $(ROOT)/sdk/third_party/monocypher/monocypher.c -o $@

$(OUT)/firewall_test: firewall_test.c test.h $(ROOT)/net/fw_core.c $(ROOT)/net/fw_core.h $(ROOT)/net/fw_ask.c \
                       $(ROOT)/net/fw_ask.h $(ROOT)/sdk/include/appid.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(ROOT)/net firewall_test.c $(ROOT)/net/fw_core.c $(ROOT)/net/fw_ask.c -o $@

$(OUT)/diskscan_test: diskscan_test.c ntfs_img.h test.h $(ROOT)/lib/diskscan.c $(ROOT)/lib/gpt.c $(ROOT)/include/diskscan.h \
                       $(ROOT)/include/gpt.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) diskscan_test.c $(ROOT)/lib/diskscan.c $(ROOT)/lib/gpt.c $(ROOT)/sdk/lib/utf8.c -o $@

$(OUT)/volname_test: volname_test.c test.h $(ROOT)/lib/volname.c $(ROOT)/sdk/lib/utf8.c $(ROOT)/include/volname.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) volname_test.c $(ROOT)/lib/volname.c $(ROOT)/sdk/lib/utf8.c -o $@

$(OUT)/fatread_test: fatread_test.c test.h $(ROOT)/lib/fatread.c $(ROOT)/include/fatread.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) fatread_test.c $(ROOT)/lib/fatread.c -o $@

$(OUT)/espfs_test: espfs_test.c test.h $(ROOT)/lib/espfs.c $(ROOT)/include/espfs.h $(ROOT)/lib/diskscan.c $(ROOT)/lib/gpt.c
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) espfs_test.c $(ROOT)/lib/espfs.c $(ROOT)/lib/diskscan.c $(ROOT)/lib/gpt.c $(ROOT)/sdk/lib/utf8.c -o $@

# The writer of an installed disk and its loader: the slots, the image checks of lib/ab.c, the choice of a slot
INSTALL_SRCS := $(addprefix $(ROOT)/,lib/installwrite.c lib/espfs.c lib/diskscan.c lib/gpt.c sdk/lib/utf8.c lib/ab.c \
                  sdk/lib/sha256.c lib/abboot.c arch/x86_64/slotload.c sdk/third_party/monocypher/monocypher.c \
                  sdk/third_party/monocypher/monocypher-ed25519.c)
$(OUT)/installwrite_test: installwrite_test.c test.h stubs/ab/kernel.h stubs/ab/update_pubkey.h $(INSTALL_SRCS) \
                           $(ROOT)/include/installwrite.h $(ROOT)/arch/x86_64/slotload.h $(ROOT)/include/abboot.h $(ROOT)/include/ab.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/ab $(HOSTCFLAGS) -I$(ROOT)/soc/qemu-pc -I$(ROOT)/sdk/third_party/monocypher installwrite_test.c \
	    $(INSTALL_SRCS) -o $@

# Driver modules: which of them are for the devices of this machine
$(OUT)/driver_match_test: driver_match_test.c test.h $(ROOT)/kernel/driver_match.c $(ROOT)/include/kmod.h $(ROOT)/include/driver.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) driver_match_test.c $(ROOT)/kernel/driver_match.c -o $@

$(OUT)/driver_missing_test: driver_missing_test.c test.h $(ROOT)/sdk/kernel/driver_missing.c $(ROOT)/sdk/include/driver_notice.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) driver_missing_test.c $(ROOT)/sdk/kernel/driver_missing.c -o $@

$(OUT)/firmware_name_test: firmware_name_test.c test.h $(ROOT)/lib/firmware_name.c $(ROOT)/include/firmware.h
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) firmware_name_test.c $(ROOT)/lib/firmware_name.c -o $@

# Driver modules: the check of a file and its relocation (docs/drivers/driver-modules.md)
KMOD_SRCS := $(addprefix $(ROOT)/,kernel/kmod_check.c sdk/lib/sha256.c sdk/third_party/monocypher/monocypher.c \
               sdk/third_party/monocypher/monocypher-ed25519.c)
$(OUT)/kmod_test: kmod_test.c test.h $(KMOD_SRCS) $(ROOT)/include/kmod.h $(ROOT)/sdk/include/pkg.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/ab $(HOSTCFLAGS) -I$(ROOT)/sdk/third_party/monocypher kmod_test.c $(KMOD_SRCS) -o $@

# The files of a new data volume and the reinstallation that keeps them
KEEP_SRCS := $(addprefix $(ROOT)/,lib/installwrite.c lib/installkeep.c lib/installfiles.c lib/espfs.c lib/diskscan.c \
               lib/gpt.c sdk/lib/utf8.c lib/ab.c sdk/lib/sha256.c sdk/third_party/monocypher/monocypher.c \
               sdk/third_party/monocypher/monocypher-ed25519.c) $(wildcard $(ROOT)/senfs/src/*.c)
$(OUT)/installkeep_test: installkeep_test.c test.h stubs/ab/kernel.h stubs/ab/update_pubkey.h $(KEEP_SRCS) \
                          $(ROOT)/include/installwrite.h $(ROOT)/include/installkeep.h $(ROOT)/include/installfiles.h
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/ab $(HOSTCFLAGS) -DCONFIG_SENFS -I$(ROOT)/senfs/include -I$(ROOT)/senfs/src -I$(ROOT)/soc/qemu-pc \
	    -I$(ROOT)/sdk/third_party/monocypher installkeep_test.c $(KEEP_SRCS) -o $@

$(OUT)/diskreport_test: diskreport_test.c test.h ntfs_img.h $(ROOT)/include/diskreport.h \
                        $(addprefix $(ROOT)/lib/,diskreport.c diskguard.c diskscan.c gpt.c) $(ROOT)/sdk/lib/utf8.c
	@mkdir -p $(OUT)
	$(HOSTCC) $(HOSTCFLAGS) diskreport_test.c $(addprefix $(ROOT)/lib/,diskreport.c diskguard.c diskscan.c gpt.c) $(ROOT)/sdk/lib/utf8.c -o $@

$(OUT)/diskseen_test: diskseen_test.c test.h stubs/ab/kernel.h $(ROOT)/include/diskseen.h \
                      $(addprefix $(ROOT)/lib/,diskseen.c gpt.c) $(ROOT)/sdk/lib/utf8.c $(ROOT)/sdk/lib/sha256.c
	@mkdir -p $(OUT)
	$(HOSTCC) -Istubs/ab $(HOSTCFLAGS) -I$(ROOT)/sdk/third_party/monocypher diskseen_test.c \
	    $(addprefix $(ROOT)/lib/,diskseen.c gpt.c) $(ROOT)/sdk/lib/utf8.c $(ROOT)/sdk/lib/sha256.c $(ROOT)/sdk/third_party/monocypher/monocypher.c -o $@

$(OUT)/diskmount_test: diskmount_test.c test.h $(wildcard diskstub/*.h) $(ROOT)/kernel/disk_mount.c \
                       $(ROOT)/include/disks.h $(ROOT)/include/disk_service.h $(ROOT)/include/vfs.h
	@mkdir -p $(OUT)/mountinc
	cp $(ROOT)/include/vfs.h $(OUT)/mountinc/vfs.h
	$(HOSTCC) -Idiskstub -I$(OUT)/mountinc -Ishim/arch -I. $(HOSTCFLAGS) -DCONFIG_SENFS diskmount_test.c -o $@

TESTS := dmar_test volname_test diskscan_test diskguard_test gpt_test rootdisk_test render_test ramrange_test bootpath_test gopmode_test cmos_time_test page_test splash_test display_test igd_test glue_test glue_test_full glue_test_nohook dump_test notify_test restrict_test devmark_test fullscreen_test rowspan_test pointer_accel_test helper_test keyapp_rules_test privacy_test fsd_create_test fsync_dir_test usb_stall_test senfs_times_test utimens_test realpath_test sshd_keys_test firewall_test hwp_test acpi_ec_test smc_test usb_retry_test usb_medium_test usb_ring_test hdmi_audio_test execlists_test render_guard_test render_guard_test_restart espfs_test fatread_test installwrite_test installkeep_test diskreport_test diskseen_test diskmount_test bt_crypto_test bt_test usb_bt_test wifi_test mt7601u_test usb_hid_apple_test usb_hid_mouse_test cdc_ecm_test frameshown_test screencopy_test gpuwin_test turns_test gpu_queue_test compose_gate_test compose_gate_root_test test_handoff fifo_test gpu_desktop_test kmod_test driver_match_test driver_missing_test firmware_name_test fsd_wb_test writeback_test pstate_test cstate_test cpupolicy_test printf_test igd8_test igd_gen_test dump8_test bwfm_test
run: $(TESTS:%=$(OUT)/%) check-dump
	for t in $(TESTS); do $(OUT)/$$t || exit 1; done

# A dump build (IGD_DUMP=1) must hold nothing that writes: check the object file, and that the driver refuses
# to be compiled into such a build
check-dump:
	@mkdir -p $(OUT)
	sh check-dump.sh "$(HOSTCC)" $(ROOT) $(OUT)

clean:
	rm -rf $(OUT)
.PHONY: all run check-dump check-kernel clean
