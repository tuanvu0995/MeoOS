# QEMU "q35" PC, x86-64: 16550 console on COM1, 8259 interrupt controller, PIT tick, TSC clock, ramfb
# framebuffer, virtio-pci disk, keyboard, tablet, network and entropy device. Build: make SOC=qemu-pc BUILD=build-amd64
# Run: make SOC=qemu-pc BUILD=build-amd64 qemu          See docs/amd64-qemu.md.
ARCH     := x86_64
CROSS    ?= x86_64-elf-
LDSCRIPT := soc/qemu-pc/link.ld
# Cores the kernel can use (include/smp.h): hyper-threads count, and a mask of cores is one 32-bit word.
SOC_CFLAGS += -DMAX_CPUS=32
SOC_SRCS := drivers/bus/virtio_pci.c drivers/video/bootfb.c
# The internal disks, read only (docs/internal-disks.md)
SOC_SRCS += drivers/storage/report.c drivers/storage/nvme.c drivers/storage/ahci.c
# The native Intel display driver writes to the graphics hardware and is not cleared for a real PC yet
# (docs/pc-boot.md): it is linked only when asked for. tools/pc-boot-test.py checks that it is not.
IGD ?= 0
INTEL_GPU_SRCS :=
ifeq ($(IGD),1)
INTEL_GPU_SRCS += $(addprefix drivers/intel/,igd.c igd_c3os.c igd_flipcmd.c ggtt.c igd_gen12.c)
SOC_CFLAGS += -DCONFIG_IGD
# The same display core with the Gen8 (Broadwell) table in place of the Gen12 one: the module intel_gen8, made only
# with MODULES=1 (Makefile), since one kernel holds one generation table (drivers/intel/igd_gen.h)
INTEL_GEN8_SRCS := $(addprefix drivers/intel/,intel_gen8.c igd.c igd_c3os.c igd_flipcmd.c ggtt.c igd_gen8.c)
# the driver asks whether the GPU's DMA is translated before it writes (dmar.c, include/iommu.h)
SOC_CFLAGS += -DCONFIG_IOMMU_QUERY
endif
# IGD_RENDER_TEST=1 is IGD_RENDER=1 for the first runs on a real PC: the program gpurender is in the image, and
# the engine runs the kernel's own batch in place of the program's (docs/intel-render-design.md, "The first
# experiment")
IGD_RENDER_TEST ?= 0
ifeq ($(IGD_RENDER_TEST),1)
override IGD_RENDER := 1
override IGD_RENDER_GUARD := 1
IGD_LOST_RESTART ?= 1
SOC_CFLAGS += -DIGD_RENDER_TEST=1
endif
# IGD_RENDER=1: the render side of the Intel GPU as the driver behind /dev/gpu0 (docs/intel-render-design.md,
# "On a PC"). It writes to the GPU from the first submission on.
IGD_RENDER ?= 0
ifeq ($(IGD_RENDER),1)
INTEL_GPU_SRCS += $(addprefix drivers/intel/,render.c render_c3os.c ppgtt.c query.c context.c execbuf.c execlists.c clock.c lrc.c gt.c chip.c privtest.c testbatch.c hangtest.c isotest.c spectest.c denytest.c turns.c)
# the rule for the global GTT, which the display driver links too
INTEL_GPU_SRCS += $(filter-out $(INTEL_GPU_SRCS),drivers/intel/ggtt.c)
SOC_CFLAGS += -DCONFIG_IGD_RENDER
# The guard of render_guard.c is part of every such build: its deadline, its restart of a GPU that cannot be reset and
# its refusal of kexec. IGD_RENDER_GUARD=1, for debugging a machine, also starts in its guarded mode: every GPU
# operation holds the stick's writes and is logged step by step, about 20 s a submission ("igdmode" switches).
INTEL_GPU_SRCS += drivers/intel/render_guard.c
# part of the kernel also when the driver is a module: they never touch the GPU, and the trap handler, the file
# system and kexec ask them
SOC_SRCS += drivers/intel/igd_guard.c drivers/intel/igd_guard_pc.c
SOC_CFLAGS += -DIGD_GUARD=1
IGD_RENDER_GUARD ?= 0
ifeq ($(IGD_RENDER_GUARD),1)
SOC_CFLAGS += -DIGD_RENDER_GUARD=1
endif
# IGD_CLOCK=1: the render side asks for the GT clock: the highest for work, the lowest after a pause. Off until the
# PC has shown that the clock is the cause of slow work (docs/intel-render-design.md, "The GT clock").
IGD_CLOCK ?= 0
ifeq ($(IGD_CLOCK),1)
SOC_CFLAGS += -DIGD_CLOCK=1
endif
# IGD_LOST_RESTART=1, for test kernels: a lost GPU restarts the machine after 60 s. Without it the machine stays up
# and restarts by itself only if the GPU is not quiet (docs/intel-render-design.md, "A lost GPU").
IGD_LOST_RESTART ?= 0
ifeq ($(IGD_LOST_RESTART),1)
SOC_CFLAGS += -DIGD_LOST_RESTART=1
endif
endif
# IGD_DUMP=1: a kernel that only reads an Intel GPU and logs what it holds, listed or not (docs/intel-gpu-design.md,
# "Register dump"). It is built with nothing that writes to the chip, so every switch that would add such code is
# refused; the sound driver, which talks to the GPU's codec, is off.
IGD_DUMP ?= 0
ifeq ($(IGD_DUMP),1)
ifneq ($(filter 1,$(IGD) $(IGD_RENDER) $(IGD_RENDER_TEST) $(IGD_AUDIO) $(AUDIO)),)
$(error IGD_DUMP=1 only reads the GPU: not with IGD=1, IGD_RENDER=1, IGD_RENDER_TEST=1, IGD_AUDIO=1 or AUDIO=1)
endif
AUDIO ?= 0
SOC_SRCS += drivers/intel/igd_dump.c drivers/intel/intel_gpu.c
SOC_CFLAGS += -DIGD_DUMP=1 -DCONFIG_IOMMU_QUERY
endif
# What writes to the GPU asks first whether its DMA is translated (dmar.c, include/iommu.h): the driver and the
# render driver. Without this they get the default of drivers/iommu.c, "unknown", and do nothing.
ifneq ($(filter drivers/intel/igd_c3os.c drivers/intel/render_c3os.c,$(INTEL_GPU_SRCS)),)
SOC_CFLAGS += -DCONFIG_IOMMU_QUERY
endif
# IGD_AUDIO=1: the graphics side of HDMI sound (include/igd_audio.h, docs/intel-gpu-design.md "HDMI sound"), with
# or without the display driver. On in a PC image, like AUDIO; IGD_AUDIO= turns it off.
ifneq ($(filter pc-image,$(MAKECMDGOALS)),)
ifneq ($(IGD_DUMP),1)
IGD_AUDIO ?= 1
endif
endif
IGD_AUDIO ?= 0
ifeq ($(IGD_AUDIO),1)
ifeq ($(IGD_DUMP),1)
$(error IGD_AUDIO=1 writes the GPU: not in a register dump build)
endif
INTEL_GPU_SRCS += $(addprefix drivers/intel/,hdmi_audio.c hdmi_audio_c3os.c eld.c)
SOC_CFLAGS += -DCONFIG_IGD_AUDIO
endif
# The parts chosen above are one driver, intel_gpu: a module with MODULES=1 (docs/gpu-driver-module.md)
ifneq ($(INTEL_GPU_SRCS),)
INTEL_GPU_SRCS := drivers/intel/intel_gpu.c $(INTEL_GPU_SRCS)
SOC_SRCS += $(INTEL_GPU_SRCS)
SOC_CFLAGS += -DCONFIG_INTEL_GPU
endif
# A PC booted by UEFI goes straight to the desktop; BOOTCON_HOLD=1 keeps the kernel log on screen until a key is
# pressed, on every boot (docs/pc-boot.md)
# KEXEC=1 builds the command that starts another kernel without the firmware (docs/kexec.md). Development
# builds only.
KEXEC ?= 0
ifeq ($(KEXEC),1)
SOC_CFLAGS += -DCONFIG_KEXEC
# for tools/kexec-test.py only: the image behaves as if a device could not be stopped
# Test builds only: the USB driver withholds one Disable Slot command, so that aborting a command is run
ifeq ($(USB_TEST_ABORT),1)
SOC_CFLAGS += -DUSB_TEST_ABORT
endif
ifeq ($(KEXEC_TEST_STUCK),1)
SOC_CFLAGS += -DKEXEC_TEST_STUCK
endif
endif
BOOTCON_HOLD ?= 0
ifeq ($(BOOTCON_HOLD),1)
SOC_CFLAGS += -DBOOTCON_HOLD
endif

# QEMU's Multiboot loader takes the flat binary (the ELF is 64-bit, which Multiboot 1 cannot load)
.DEFAULT_GOAL := $(BUILD)/c3os.bin

QEMU     ?= qemu-system-x86_64
# 2 GB is the minimum supported configuration
QEMU_MEM ?= 2G
# "max" exposes RDRAND/RDSEED; with QEMU_ACCEL=kvm or hvf (on an x86 host) it is the host CPU
QEMU_CPU ?= max
# A persistent disk (raw image, created on first use) holds the root filesystem; delete it to start fresh
DISK      ?= $(BUILD)/disk.img
DISK_MB   ?= 4096
$(DISK):
	@mkdir -p $(dir $@)
	test -e $@ || dd if=/dev/zero of=$@ bs=1048576 count=0 seek=$(DISK_MB) 2>/dev/null    # sparse; never over a disk

# Network: QEMU's user-mode NAT (guest 10.0.2.15, gateway 10.0.2.2, DNS 10.0.2.3). The guest's ssh and http
# ports are reachable on this computer only (127.0.0.1) at SSH_PORT and HTTP_PORT. QEMU_NET= turns it off.
SSH_PORT  ?= 2222
HTTP_PORT ?= 8080
QEMU_NET  ?= -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$(SSH_PORT)-:22,hostfwd=tcp:127.0.0.1:$(HTTP_PORT)-:80 \
             -device virtio-net-pci,netdev=n0
# Entropy from the host next to the CPU's RDSEED/RDRAND; the only source with a CPU model that has neither
QEMU_RNG  ?= -device virtio-rng-pci

QEMU_ARGS = -M q35$(if $(QEMU_ACCEL),$(comma)accel=$(QEMU_ACCEL)) -cpu $(QEMU_CPU) -m $(QEMU_MEM) -kernel $(BUILD)/c3os.bin \
            -vga none -device ramfb -device virtio-keyboard-pci -device virtio-tablet-pci \
            -drive file=$(DISK),if=none,format=raw,id=hd0 -device virtio-blk-pci,drive=hd0 \
            $(QEMU_NET) $(QEMU_RNG)
comma := ,

# Window with the GUI; the shell is on the terminal that started make (stdio)
qemu: $(BUILD)/c3os.bin $(DISK)
	$(QEMU) $(QEMU_ARGS) $(QEMU_WINDOW) -serial mon:stdio

# No window: the shell on stdio only (Ctrl-A X quits)
qemu-nographic: $(BUILD)/c3os.bin $(DISK)
	$(QEMU) $(QEMU_ARGS) -display none -serial mon:stdio

# The same image started by UEFI firmware (OVMF) as \EFI\BOOT\BOOTX64.EFI: QEMU presents the directory
# $(BUILD)/esp as a FAT disk. OVMF is the firmware file that comes with QEMU (Linux distributions call it
# OVMF_CODE.fd).
OVMF ?= $(firstword $(wildcard /opt/homebrew/share/qemu/edk2-x86_64-code.fd /usr/local/share/qemu/edk2-x86_64-code.fd \
          /usr/share/OVMF/OVMF_CODE.fd /usr/share/edk2/ovmf/OVMF_CODE.fd))
ESP  := $(BUILD)/esp
$(ESP)/EFI/BOOT/BOOTX64.EFI: $(BUILD)/c3os.bin
	@mkdir -p $(dir $@)
	cp $< $@
QEMU_UEFI_ARGS = $(subst -kernel $(BUILD)/c3os.bin,-drive if=pflash$(comma)format=raw$(comma)readonly=on$(comma)file=$(OVMF) \
                 -drive file=fat:rw:$(ESP)$(comma)format=raw$(comma)if=none$(comma)id=esp -device ide-hd$(comma)drive=esp$(comma)bootindex=0,$(QEMU_ARGS))
qemu-uefi: $(ESP)/EFI/BOOT/BOOTX64.EFI $(DISK)
	$(QEMU) $(QEMU_UEFI_ARGS) -serial mon:stdio
qemu-uefi-nographic: $(ESP)/EFI/BOOT/BOOTX64.EFI $(DISK)
	$(QEMU) $(QEMU_UEFI_ARGS) -display none -serial mon:stdio

.PHONY: qemu qemu-nographic qemu-uefi qemu-uefi-nographic

# The PC's image has sound (docs/audio-design.md); other goals keep the Makefile's default. AUDIO= turns it off.
ifneq ($(filter pc-image,$(MAKECMDGOALS)),)
AUDIO ?= 1
endif
# The sound driver asks whether its device's DMA is translated before it writes (dmar.c, include/iommu.h)
ifeq ($(AUDIO),1)
SOC_CFLAGS += -DCONFIG_IOMMU_QUERY
endif

# The boot stick of a real PC (docs/pc-boot.md, docs/stick-layout.md), for a stick of PC_DISK_SECTORS sectors:
#   senos-pc.img  a sparse image of the whole stick: GPT, a 64 MB FAT32 system partition with the system as
#                 \EFI\BOOT\BOOTX64.EFI and the log files, and one SenFS volume on the rest
#   senos-pc.ext  what has to be on the stick, taken from that image (tools/pc-extents.py): this file is given
#                 to the tool that writes the stick
# With SSH_KEY (a public key file) the volume holds what lets the owner of that key log in over SSH. PC_IDS
# names a file outside the repository that keeps the GUIDs of one stick, so that an update finds its table;
# without it they are random. Files only: writing a stick is done by hand.
PC_IMAGE        := $(BUILD)/senos-pc.img
PC_EXTENTS      := $(BUILD)/senos-pc.ext
PC_DISK_SECTORS ?= 240328704
# The firmware partition is small, as the one a real PC is known to start from; the rest of the first 4 GB is
# reserved for the system (docs/stick-layout.md)
PC_ESP_MB       := 64
PC_SYSTEM_MB    := 4032
PC_IDS          ?=
SSH_KEY         ?=
# PC_FIRMWARE: a folder outside the source tree whose files go to /data/firmware/ of the stick's volume, for
# devices whose firmware is not part of MeoOS (docs/wifi.md). Empty by default. Only a full write of the stick
# puts the volume on it. An image with firmware is for the builder's own machine, never one to hand out.
PC_FIRMWARE     ?=
# SYSTEM_IMAGE: the signed image the stick's installer writes, another build's system.upd; it goes to the system
# partition as SENOS/SYSTEM.UPD (docs/installer-design.md, "The install stick")
SYSTEM_IMAGE    ?=
PC_LAYOUT        = --disk-sectors $(PC_DISK_SECTORS) --esp-mb $(PC_ESP_MB) --system-mb $(PC_SYSTEM_MB)
ifneq ($(filter pc-image,$(MAKECMDGOALS)),)
ifneq ($(PC_FIRMWARE),)
ifeq ($(MEOOS_INSTALL_STICK),1)
$(error PC_FIRMWARE is not allowed for an install stick: that image is made to be handed out)
endif
endif
endif
pc-image: $(PC_IMAGE)
$(PC_IMAGE): $(BUILD)/c3os.bin tools/mkgpt.py tools/mkesp.py tools/pc-data.py tools/pc-extents.py $(SSH_KEY) $(SYSTEM_IMAGE) FORCE
	rm -f $@.tmp $(PC_EXTENTS)
	$(MAKE) -C senfs tool BUILD=build
	set -e; size=$$($(PYTHON) tools/mkgpt.py $(PC_LAYOUT) --layout | awk '{ print $$2 / 2 "K" }'); \
	    $(PYTHON) tools/pc-data.py --senfs senfs/build/senfs $(if $(SSH_KEY),--ssh-key $(SSH_KEY)) $(if $(PC_FIRMWARE),--firmware "$(PC_FIRMWARE)") --size $$size $(BUILD)/pc-data.img
	$(PYTHON) tools/mkgpt.py -o $@.tmp $(PC_LAYOUT) --volume $(BUILD)/pc-data.img $(if $(PC_IDS),--ids $(PC_IDS))
	$(PYTHON) tools/mkesp.py $@.tmp EFI/BOOT/BOOTX64.EFI=$(BUILD)/c3os.bin SENOS/KERNEL.LOG=zero:4096 SENOS/LAST.LOG=zero:4096 SENOS/RAM.LOG=zero:256 SENOS/BOOT.LOG=zero:64 $(if $(SYSTEM_IMAGE),SENOS/SYSTEM.UPD=$(SYSTEM_IMAGE))
	$(PYTHON) tools/pc-extents.py $@.tmp $(PC_EXTENTS)
	rm -f $(BUILD)/pc-data.img
	mv $@.tmp $@
.PHONY: pc-image

# System updates (docs/updates.md): the shared code needs the public key that updates are signed with.
# Same variables as soc/qemu-virt/update.mk; the stage loader and A/B disk targets are not ported yet.
PYTHON          ?= python3
UPDATE_TEST_KEY := .test-keys/update-test-key
UPDATE_PUBKEY   ?=
UPDATE_PUBFILE  := $(if $(strip $(UPDATE_PUBKEY)),$(UPDATE_PUBKEY),$(UPDATE_TEST_KEY).pub)
UPDATE_SIGN_KEY ?= $(if $(strip $(UPDATE_PUBKEY)),,$(UPDATE_TEST_KEY))
$(UPDATE_TEST_KEY):
	$(PYTHON) tools/c3update.py keygen-test $(UPDATE_TEST_KEY)
$(UPDATE_TEST_KEY).pub: $(UPDATE_TEST_KEY)
	@test -f $@
PUBKEY_H := $(BUILD)/gen/update_pubkey.h
# UPDATE_SPARE_PUBKEY: public key files of spare keys. The loader and the system take an update that any of them
# signed; the loader of an installed disk is never rewritten, so a spare must be there at the installation.
UPDATE_SPARE_PUBKEY ?=
$(PUBKEY_H): $(UPDATE_PUBFILE) $(UPDATE_SPARE_PUBKEY) tools/c3update.py FORCE
	@mkdir -p $(dir $@)
	@$(PYTHON) tools/c3update.py pubkey-header $(UPDATE_PUBFILE) $(addprefix --spare ,$(UPDATE_SPARE_PUBKEY)) > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@
SOC_CFLAGS += -I$(BUILD)/gen
$(BUILD)/lib/ab.c.o: $(PUBKEY_H)
$(BUILD)/kernel/update.c.o: CFLAGS += $(UPDATE_DEFS)
# The signed system image: what the installer writes (docs/installer-design.md). A kernel that writes internal
# disks of others (DISK_INTERNAL_GRANT, _ERASE) is never made into one (tools/c3update.py).
$(BUILD)/system.upd: $(BUILD)/c3os.bin tools/c3update.py tools/c3version.py $(UPDATE_SIGN_KEY)
	@test -n "$(UPDATE_SIGN_KEY)" || { echo "set UPDATE_SIGN_KEY=<private key file> to sign the system image"; exit 1; }
	$(PYTHON) tools/c3update.py image --soc qemu-pc --key $(UPDATE_SIGN_KEY) --version $(VERSION) --name "meoos-$(VERSION)+$$(cat $(BUILD_NUMBER_FILE))" -o $@ $<
