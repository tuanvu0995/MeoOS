# QEMU "virt" machine, AArch64 (Cortex-A53/A57), 2 cores, 128MB RAM, PL011 console, GICv2 or v3, generic timer,
# ramfb framebuffer and virtio-input keyboard/tablet. Build: make SOC=qemu-virt   Run: make SOC=qemu-virt qemu
# On an Apple Silicon Mac, make qemu-hvf runs it on the real CPU instead (docs/platforms/arm64-qemu.md).
ARCH     := arm64
CROSS    ?= aarch64-elf-
LDSCRIPT := soc/qemu-virt/link.ld

.DEFAULT_GOAL := $(BUILD)/c3os.elf

# Disk, network, input and entropy are virtio-mmio devices; virtio-pci is for the optional GPU (docs/graphics/virtio-gpu.md)
SOC_SRCS := drivers/bus/virtio_mmio.c drivers/bus/virtio_pci.c

QEMU     ?= qemu-system-aarch64
QEMU_MEM ?= 128M
# Cores of the virtual machine (-smp). The kernel uses up to MAX_CPUS (include/smp.h); 1 works too.
QEMU_SMP ?= 2
# ACCEL=tcg (default): QEMU emulates a Cortex-A57 with a GICv2; this is what the tests run on.
# ACCEL=hvf: the guest runs on the host CPU through macOS's Hypervisor.framework. HVF has no GICv2,
# so the machine gets a GICv3; the kernel drives either (soc/qemu-virt/gic.c).
ACCEL    ?= tcg
# highmem-ecam=off: the PCIe configuration space must be in the first gigabyte (soc/qemu-virt/pci_host.c)
ifeq ($(ACCEL),hvf)
QEMU_MACH = -M virt,gic-version=3,highmem-ecam=off -accel hvf -cpu host
else
QEMU_MACH = -M virt,gic-version=2,highmem-ecam=off -accel tcg -cpu cortex-a57
endif
# -global virtio-mmio.force-legacy=false: the input driver speaks the modern (version 2) virtio-mmio protocol
# A persistent disk (raw image, created on first use) holds the root filesystem; delete it to start fresh.
# It is sparse: DISK_MB is its size, not the room it takes. An existing image keeps its size (make disk-grow).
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
             -device virtio-net-device,netdev=n0
# Entropy for the kernel random number generator (the host's RNG). Without it ssh and passwords do not work.
QEMU_RNG  ?= -device virtio-rng-device
# Sound, for an image built with AUDIO=1 (docs/system/audio-design.md). Empty by default: no sound device. Examples:
#   QEMU_AUDIO="-audiodev wav,id=a0,path=out.wav -device virtio-sound-device,audiodev=a0"   record to a file
#   QEMU_AUDIO="-audiodev coreaudio,id=a0 -device virtio-sound-device,audiodev=a0"         the Mac's speakers
QEMU_AUDIO ?=

# The screen. QEMU_SCREEN="-device virtio-gpu-pci" shows the desktop through virtio-gpu (docs/graphics/virtio-gpu.md).
QEMU_SCREEN ?= -device ramfb

QEMU_ARGS = $(QEMU_MACH) -smp $(QEMU_SMP) -m $(QEMU_MEM) -kernel $(BUILD)/c3os.elf \
            $(QEMU_GPU) $(QEMU_SCREEN) -device virtio-keyboard-device -device virtio-tablet-device \
            -global virtio-mmio.force-legacy=false \
            -drive file=$(DISK),if=none,format=raw,id=hd0 -device virtio-blk-device,drive=hd0 \
            $(QEMU_NET) $(QEMU_RNG) $(QEMU_AUDIO)

# Window with the GUI; the shell is on the terminal that started make (stdio)
qemu: $(BUILD)/c3os.elf $(DISK)
	$(QEMU) $(QEMU_ARGS) $(QEMU_WINDOW) -serial mon:stdio

# No window: the shell on stdio only (Ctrl-A X quits)
qemu-nographic: $(BUILD)/c3os.elf $(DISK)
	$(QEMU) $(QEMU_ARGS) -display none -serial mon:stdio

# Apple Silicon Mac: near-native speed with HVF, 2 GB of RAM and a larger screen
HVF_MEM ?= 2G
HVF_W   ?= 1280
HVF_H   ?= 800
qemu-hvf:
	@$(QEMU) -accel help 2>/dev/null | grep -qx hvf || { echo "qemu-hvf: $(QEMU) has no HVF support here (needs macOS on Apple Silicon); use 'make qemu'"; exit 1; }
	$(MAKE) ACCEL=hvf QEMU_MEM=$(HVF_MEM) GUI_W=$(HVF_W) GUI_H=$(HVF_H) qemu

.PHONY: qemu qemu-nographic qemu-hvf

# The desktop with a virtio-gpu that offers Vulkan (Venus) on an Apple Silicon Mac: docs/graphics/virtio-gpu.md. Needs a
# QEMU and virglrenderer built with Venus, which stock QEMU on macOS is not: VENUS_QEMU is that binary,
# VENUS_LIBS the directory of its Vulkan loader, VENUS_ICD the MoltenVK ICD file. hostmem must stay at 256M:
# the guest maps PCI memory below 1 GB only. The desktop is shown by the same GPU (no ramfb, one window).
VENUS_QEMU    ?=
VENUS_LIBS    ?=
VENUS_ICD     ?=
VENUS_DISPLAY ?= cocoa,gl=es
qemu-venus: $(BUILD)/c3os.elf $(DISK)
	@test -n "$(VENUS_QEMU)" || { echo "qemu-venus: set VENUS_QEMU (and VENUS_LIBS, VENUS_ICD), see docs/graphics/virtio-gpu.md"; exit 1; }
	DYLD_FALLBACK_LIBRARY_PATH="$(VENUS_LIBS)" VK_DRIVER_FILES="$(VENUS_ICD)" $(MAKE) ACCEL=hvf QEMU_MEM=$(HVF_MEM) \
	    QEMU="$(VENUS_QEMU)" QEMU_SCREEN= QEMU_WINDOW= QEMU_GPU="-device virtio-gpu-gl-pci,hostmem=256M,blob=true,venus=true -display $(VENUS_DISPLAY)" qemu
.PHONY: qemu-venus

# A/B system slots, signed updates, stage loader
include soc/qemu-virt/update.mk

# ---- USB (docs/drivers/usb.md): the same machine, but keyboard, mouse and the system disk are USB devices on an xHCI
# controller and there is no virtio disk or input device.
#   make BUILD=build-arm64 qemu-usb                 (qemu-usb-nographic: no window)
#   make BUILD=build-arm64 usb-stick                a boot-stick shaped image: GPT, EFI system partition (empty),
#                                                   MeoOS partition with the A/B layout
#   make BUILD=build-arm64 qemu-usb USB_DISK=build-arm64/usb-stick.img
# The automated checks are tools/usb-test.py.
USB_DISK     ?= $(BUILD)/usb-disk.img
USB_DISK_MB  ?= 512
USB_STICK    ?= $(BUILD)/usb-stick.img
$(BUILD)/usb-disk.img:
	@mkdir -p $(dir $@)
	test -e $@ || dd if=/dev/zero of=$@ bs=1048576 count=0 seek=$(USB_DISK_MB) 2>/dev/null
$(USB_STICK): $(BUILD)/system.upd tools/mkgpt.py
	$(PYTHON) tools/c3update.py disk -o $@.ab --size-mb $(USB_DISK_MB) $(BUILD)/system.upd
	$(PYTHON) tools/mkgpt.py -o $@ $@.ab
	@rm -f $@.ab
usb-stick: $(USB_STICK)

QEMU_USB_ARGS = $(QEMU_MACH) -smp $(QEMU_SMP) -m $(QEMU_MEM) -kernel $(BUILD)/c3os.elf $(QEMU_GPU) $(QEMU_SCREEN) \
            -device qemu-xhci -device usb-kbd -device usb-mouse \
            -drive file=$(USB_DISK),if=none,format=raw,id=usb0 -device usb-storage,drive=usb0 \
            $(QEMU_NET) $(QEMU_RNG)
qemu-usb: $(BUILD)/c3os.elf $(USB_DISK)
	$(QEMU) $(QEMU_USB_ARGS) -serial mon:stdio
qemu-usb-nographic: $(BUILD)/c3os.elf $(USB_DISK)
	$(QEMU) $(QEMU_USB_ARGS) -display none -serial mon:stdio

.PHONY: usb-stick qemu-usb qemu-usb-nographic
