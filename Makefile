# MeoOS - a small portable OS. Pick the target with SOC=<name> (see soc/): qemu-virt (ARM64, the default)
# or qemu-pc (amd64). See docs/development/arch-porting.md.
SOC     ?= qemu-virt
BUILD   ?= build
OPT     ?= -O2

all: $(BUILD)/c3os.bin

# TEST_IMAGE=1: the one image a test round runs on (tools/test-round.py, docs/development/testing.md): every test switch at
# once. Never set for a release.
ifeq ($(TEST_IMAGE),1)
override TEST := 1
override TESTS := 1
override SANDBOX_DEMO := 1
override AUDIO := 1
override SYSAPP_TEST := 1
endif

# The desktop's window on macOS: full-grab gives the guest the key combinations that macOS would keep, such as
# Cmd+Space and Cmd+Tab, while the window has the input (docs/platforms/arm64-qemu.md). QEMU_WINDOW= turns it off.
ifeq ($(shell uname -s),Darwin)
QEMU_WINDOW ?= -display cocoa,full-grab=on
endif

ifeq ($(wildcard sdk/library.mk),)
$(error sdk/ is empty. It is a git submodule: run "git submodule update --init" (README.md, "Get the source"))
endif
include tools/hostsdk.mk
include soc/$(SOC)/soc.mk
include arch/$(ARCH)/arch.mk

# COMPOSER_ROOT=1: a test image in which a program on the disk, run by root outside every sandbox from a file
# only root may write, may be the GPU composer (include/compose_gate.h). Never for a release: the stick image
# targets refuse it unless COMPOSER_ROOT_TEST_IMAGE=1 says that this one is a test stick, and
# tools/release-check.py refuses the kernel.
ifeq ($(COMPOSER_ROOT),1)
override SOC_CFLAGS += -DCOMPOSER_ROOT
ifneq ($(filter pc-image usb-stick qemu-usb qemu-usb-nographic,$(MAKECMDGOALS)),)
ifneq ($(COMPOSER_ROOT_TEST_IMAGE),1)
$(error COMPOSER_ROOT=1 is only for a test image: say COMPOSER_ROOT_TEST_IMAGE=1 as well)
endif
endif
ifneq ($(filter %system.upd,$(MAKECMDGOALS)),)
$(error COMPOSER_ROOT=1 is never made into an update package)
endif
endif
# COMPOSER_TEST_NOFLIP=1: a test kernel for QEMU, where the GPU desktop starts without page flips
ifeq ($(COMPOSER_TEST_NOFLIP),1)
ifneq ($(filter %system.upd pc-image usb-stick,$(MAKECMDGOALS)),)
$(error COMPOSER_TEST_NOFLIP=1 is only for a test kernel in QEMU)
endif
override SOC_CFLAGS += -DCOMPOSER_TEST_NOFLIP
endif

# TEST=1 adds the hooks the automated tests use (wininfo, uidump: gui/test_hooks.c; `gtest inj`, which the
# prompt order tests need: INPUT_INJECT_TEST, docs/graphics/gui.md). Never set in a normal or release build;
# tests/run.sh builds its own image with it in a separate BUILD directory.
ifeq ($(TEST),1)
override SOC_CFLAGS += -DC3OS_TEST -DINPUT_INJECT_TEST
endif
# CAMERA_FAKE=1 adds a camera that only exists in software (kernel/camera_fake.c, docs/apps/camera-design.md). For
# tests; never set in a normal or release build. Use a BUILD directory of its own.
ifeq ($(CAMERA_FAKE),1)
override SOC_CFLAGS += -DCAMERA_FAKE
endif

# Test builds only (docs/drivers/usb.md): no interrupt is requested for USB controllers, which are then polled as on a
# PC whose interrupt line cannot be routed.
ifeq ($(USB_NO_IRQ),1)
override SOC_CFLAGS += -DUSB_NO_IRQ
endif
# MSI=0 (amd64): no message-signalled interrupts, as on a machine that cannot have them: every device uses its
# INTx line or polls (docs/drivers/overview.md).
ifeq ($(MSI),0)
override SOC_CFLAGS += -DNO_MSI
endif

CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
SIZE    := $(CROSS)size

# Compiler cache shared by all checkouts, used only when ccache is installed
include tools/ccache.mk

# The file system on the disk (docs/system/filesystem.md): one driver from fs/ is linked, FS=senfs (default, library in
# senfs/) or FS=littlefs; use a build directory per choice.
FS ?= senfs
ifeq ($(FS),littlefs)
FS_DRV  := fs/lfs_drv.c
FS_INC  := -Ithird_party/littlefs
FS_SRCS := third_party/littlefs/lfs.c third_party/littlefs/lfs_util.c
else ifeq ($(FS),senfs)
FS_DRV  := fs/senfs_drv.c
FS_INC  := -Isenfs/include -Isenfs/src
FS_LIB  := $(wildcard senfs/src/*.c)        # our own code: built with the kernel's warnings
ifeq ($(strip $(FS_LIB)),)
$(error senfs/ is empty. It is a git submodule: run "git submodule update --init" (README.md, "Get the source"))
endif
else
$(error FS must be littlefs or senfs)
endif
FS_DRIVERS := fs/lfs_drv.c fs/senfs_drv.c

CFLAGS  := $(ARCH_CFLAGS) $(SOC_CFLAGS) $(OPT) -g -ffreestanding -nostdlib -MMD -MP \
           -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fno-common -ffunction-sections -fdata-sections \
           -Isdk/include -Iinclude -Iinclude/libc -Isdk/include/libc -Iarch/$(ARCH) -Isdk/arch/$(ARCH) -Isdk/audio -Isoc/$(SOC) -Idrivers -Inet $(FS_INC) \
           -Ithird_party/lwip/src/include -Isdk/third_party/monocypher
# TESTS=1: a kernel for the test tools: test commands (-DC3_TESTS) and the test programs of user/tests
CFLAGS  += $(if $(TESTS),-DC3_TESTS)
# LOCKSTAT=1: measure how long the kernel lock is held (/proc/lockstat); TRACE=1: a ring of scheduler and display
# events (/proc/trace, tools/trace-chrome.py). Both cost time on every lock or switch: for measurements only.
CFLAGS  += $(if $(filter 1,$(LOCKSTAT)),-DCONFIG_LOCKSTAT) $(if $(filter 1,$(TRACE)),-DCONFIG_TRACE)
# TEST_DEFS: further -D flags of a test build (tools/session-test.py)
CFLAGS  += $(TEST_DEFS)
# Writing internal disks, for the installer (docs/system/disks-design.md 6.2). Off by default; never for a stick image
# but the install stick.
# kernel/disk_*.c format and mount other disks with the SenFS library, where it is linked
ifeq ($(FS),senfs)
CFLAGS  += -DCONFIG_SENFS
endif
# MEOOS_INSTALL_STICK=1: the one stick image that may be built with DISK_INTERNAL_GRANT and DISK_INTERNAL_ROOT
# (docs/system/installer-design.md, "The install stick").
ifeq ($(MEOOS_INSTALL_STICK),1)
ifneq ($(filter pc-image usb-stick,$(MAKECMDGOALS)),)
ifneq ($(strip $(EXTRA_SRCS)$(TESTS)$(TEST_DEFS)),)
$(error a stick image with MEOOS_INSTALL_STICK=1 takes no test code)
endif
endif
ifeq ($(DISK_INTERNAL_ERASE),1)
$(error MEOOS_INSTALL_STICK=1 does not erase disks from the Disks app)
endif
endif
ifeq ($(DISK_INTERNAL_GRANT),1)
ifneq ($(if $(filter 1,$(MEOOS_INSTALL_STICK)),,$(filter pc-image usb-stick qemu-usb qemu-usb-nographic,$(MAKECMDGOALS))),)
$(error DISK_INTERNAL_GRANT=1 is not allowed for a stick image)
endif
CFLAGS  += -DDISK_INTERNAL_GRANT
endif
# Erasing internal disks from the Disks app, on a virtual machine only (docs/system/disks-design.md 6.3). A policy of its
# own: it does not let the installer write, and DISK_INTERNAL_GRANT does not let the Disks app erase.
ifeq ($(DISK_INTERNAL_ERASE),1)
ifneq ($(filter pc-image usb-stick qemu-usb qemu-usb-nographic,$(MAKECMDGOALS)),)
$(error DISK_INTERNAL_ERASE=1 is not allowed for a stick image)
endif
CFLAGS  += -DDISK_INTERNAL_ERASE
endif
# The system on an installed internal disk writes its own data partition (docs/system/installer-design.md). Not for a
# stick image, and no PC build before the safety review has approved it.
ifeq ($(DISK_INTERNAL_ROOT),1)
ifneq ($(if $(filter 1,$(MEOOS_INSTALL_STICK)),,$(filter pc-image usb-stick qemu-usb qemu-usb-nographic,$(MAKECMDGOALS))),)
$(error DISK_INTERNAL_ROOT=1 is not allowed for a stick image)
endif
CFLAGS  += -DDISK_INTERNAL_ROOT
endif
LDFLAGS := -T $(LDSCRIPT) -nostdlib -Wl,--gc-sections $(ARCH_LDFLAGS) $(SOC_LDFLAGS) -Wl,-Map=$(BUILD)/c3os.map
TP_FLAGS := -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_ASSERT -w

LWIP := third_party/lwip/src
TP_SRCS := $(FS_SRCS) \
           $(wildcard $(LWIP)/core/*.c $(LWIP)/core/ipv4/*.c $(LWIP)/api/*.c) $(LWIP)/netif/ethernet.c \
           sdk/third_party/monocypher/monocypher.c sdk/third_party/monocypher/monocypher-ed25519.c

# Apps: every .c file in apps/ is built in (see docs/apps/apps.md)
# Shared code, then the two hardware-specific directories (docs/development/arch-porting.md). SOC_SRCS: the bus drivers
# from drivers/bus/ that this platform uses.
SRCS := $(filter-out $(filter-out $(FS_DRV),$(FS_DRIVERS)),$(wildcard kernel/*.c proc/*.c fs/*.c shell/*.c lib/*.c lib/ssh/*.c lib/bt/*.c lib/wifi/*.c lib/*.S net/*.c apps/*.c gui/*.c drivers/*.c drivers/usb/*.c)) \
        $(wildcard arch/$(ARCH)/*.c arch/$(ARCH)/*.S soc/$(SOC)/*.c) $(SOC_SRCS)
# The sources the kernel shares with programs are the SDK's (the sdk/ submodule, sdk/library.mk)
SRCS += $(addprefix sdk/,lib/appicon.c lib/avatars.c lib/driver_list.c lib/md5.c lib/printf.c lib/repo_list.c lib/sha256.c \
        lib/string.c lib/utf8.c gui/gfx.c gui/gfx_fontdata.c gui/icons12.c kernel/driver_missing.c kernel/pkg_format.c \
        kernel/sandbox_core.c)
# PCI Wi-Fi chips of PCs and Macs (drivers/wifi/): amd64 only
SRCS += $(if $(filter x86_64,$(ARCH)),$(wildcard drivers/wifi/*.c))

# SSHD=0 leaves the SSH server (and the server side of scp) out of the image: a release image has no SSH
# server unless the user installs one (docs/network/ssh-server-package.md). The default keeps it, for development
# images, the SDK and the tests. The SSH client and the SSH library are always built.
SSHD ?= 1
ifeq ($(SSHD),0)
SRCS   := $(filter-out net/sshd.c net/sshd_auth.c net/scp.c,$(SRCS))
CFLAGS += -DCONFIG_NO_SSHD
endif

# Sound (audio/ and its drivers) is built only with AUDIO=1 (docs/system/audio-design.md).
AUDIO ?=
AUDIO_SRCS := $(wildcard audio/*.c) drivers/vsnd.c $(wildcard drivers/hda*.c)
SRCS := $(filter-out $(AUDIO_SRCS),$(SRCS))
ifeq ($(AUDIO),1)
SRCS   += $(AUDIO_SRCS)
CFLAGS += -DCONFIG_AUDIO
endif

# MODULES=1: these drivers are signed files of their own instead of a part of the kernel (docs/drivers/driver-modules.md).
# The default on amd64; MODULES= links them into the kernel.
# A driver directory other than drivers/ is named with the driver: KMOD_PATH_<name>. A driver whose files do not
# carry its name lists them, the one with DRIVER() first: KMOD_LIST_<name>.
MODULES ?= $(if $(filter x86_64,$(ARCH)),1)
# MODULES_ALSO: more drivers as modules. tools/module-qemu-test.py and tools/usb-test.py take a build with
# MODULES_ALSO=usb_hid, to test a USB class driver as a module with a device QEMU has.
MODULES_ALSO ?=
MODULE_DRIVERS := vnet e1000e vinput usb_bt usb_mt7601u usb_cdc_ecm bwfm $(MODULES_ALSO)
KMOD_PATH_usb_hid := drivers/usb
KMOD_PATH_usb_bt  := drivers/usb
KMOD_PATH_usb_mt7601u := drivers/usb
KMOD_PATH_usb_cdc_ecm := drivers/usb
KMOD_PATH_bwfm := drivers/wifi
ifeq ($(AUDIO),1)
MODULE_DRIVERS += vsnd hda
endif
ifneq ($(INTEL_GPU_SRCS),)
MODULE_DRIVERS += intel_gpu
KMOD_LIST_intel_gpu := $(INTEL_GPU_SRCS)
endif
ifeq ($(MODULES),1)
ifneq ($(INTEL_GEN8_SRCS),)
MODULE_DRIVERS += intel_gen8
KMOD_LIST_intel_gen8 := $(INTEL_GEN8_SRCS)
endif
endif
ifeq ($(MODULES),1)
ifneq ($(ARCH),x86_64)
$(error MODULES=1 is only for amd64)
endif
KMOD_SRCS = $(or $(KMOD_LIST_$(1)),$(wildcard $(or $(KMOD_PATH_$(1)),drivers)/$(1).c $(or $(KMOD_PATH_$(1)),drivers)/$(1)_*.c))
SRCS   := $(filter-out $(foreach d,$(MODULE_DRIVERS),$(call KMOD_SRCS,$(d))),$(SRCS))
CFLAGS += -DCONFIG_MODULES
else
# kmod_check.c stays: the Administrator window checks driver names with it (unused code is dropped at link)
SRCS   := $(filter-out kernel/module.c kernel/module_exports.c kernel/driver_match.c,$(SRCS))
endif
SRCS += $(FS_LIB)
# EXTRA_SRCS: C files linked in for a test build only (for example tools/session-test-hooks.c)
OBJS := $(patsubst %,$(BUILD)/%.o,$(SRCS) $(TP_SRCS) $(EXTRA_SRCS))
OBJS += $(BUILD)/gen/appicons.c.o

# VBLK_DEFS=-DVBLK_TEST_NO_FLUSH: test build whose virtio-blk disk claims a write cache it cannot flush
$(BUILD)/drivers/vblk.c.o: CFLAGS += $(VBLK_DEFS)
$(BUILD)/sdk/third_party/%.c.o: sdk/third_party/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(TP_FLAGS) -c $< -o $@

$(BUILD)/third_party/%.c.o: third_party/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(TP_FLAGS) -c $< -o $@

$(BUILD)/%.c.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# System version X.Y.Z (docs/system/updates.md, "Version numbers"): the one place it is set. It becomes C3OS_VERSION
# (uname, About, the boot screen) and, as a number, the version of the update image, which a device compares to
# refuse an older one. Both reach C through a generated header, so that a changed VERSION rebuilds what shows it.
VERSION ?= 0.1.0
ifneq ($(origin SYSVER),undefined)
$(error SYSVER is gone: set VERSION=X.Y.Z)
endif
VERSION_NUMBER := $(shell $(PYTHON) tools/c3version.py number '$(VERSION)')
ifeq ($(VERSION_NUMBER),)
$(error VERSION=$(VERSION) is not a version)
endif
VERSION_H := $(BUILD)/gen/c3version.h
VERSION_DEFINES = '\#define C3OS_VERSION "$(VERSION)"' '\#define C3OS_SYSVER $(VERSION_NUMBER)u'
$(VERSION_H): FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' $(VERSION_DEFINES) | cmp -s - $@ || printf '%s\n' $(VERSION_DEFINES) > $@
CFLAGS += -DC3OS_VERSION_HEADER
$(OBJS): | $(VERSION_H)

# Build number (docs/system/updates.md, "Build numbers"): the UTC date and time, YYYYMMDDHHMM, kept apart from VERSION.
# It is stamped again only when something else was rebuilt, so a make that changes nothing keeps it. The kernel
# shows it (lib/build_number.c) and the update image's name carries it. BUILD_NUMBER=<digits> sets it instead.
BUILD_H           := $(BUILD)/gen/c3build.h
BUILD_OBJ         := $(BUILD)/lib/build_number.c.o
BUILD_NUMBER_FILE := $(BUILD)/gen/build-number
$(BUILD_H): $(filter-out $(BUILD_OBJ),$(OBJS)) $(if $(BUILD_NUMBER),FORCE)
	@mkdir -p $(dir $@)
	@n='$(BUILD_NUMBER)'; [ -n "$$n" ] || n=$$(date -u +%Y%m%d%H%M); \
	case "$$n" in *[!0-9]*) echo "BUILD_NUMBER=$$n is not a number" >&2; exit 1;; esac; \
	echo "$$n" > $(BUILD_NUMBER_FILE); \
	printf '#define MEOOS_BUILD "%s"\n' "$$n" | cmp -s - $@ || printf '#define MEOOS_BUILD "%s"\n' "$$n" > $@
$(BUILD_OBJ): $(BUILD_H)
$(BUILD_OBJ): CFLAGS += -I$(BUILD)/gen

# The installer's copy of the owner's public key (docs/system/installer-design.md): only a kernel that installs onto
# internal disks, built with SSH_KEY, holds one. Every other build gets an empty string.
INSTALL_KEY_H    := $(BUILD)/gen/install_key.h
INSTALL_KEY_FILE := $(if $(filter 1,$(DISK_INTERNAL_GRANT)),$(SSH_KEY))
$(INSTALL_KEY_H): FORCE tools/pc-data.py $(INSTALL_KEY_FILE)
	@mkdir -p $(dir $@)
	@python3 tools/pc-data.py --key-header $(if $(INSTALL_KEY_FILE),--ssh-key $(INSTALL_KEY_FILE)) > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@
$(BUILD)/kernel/disk_install.c.o: $(INSTALL_KEY_H)
$(BUILD)/kernel/disk_install.c.o: CFLAGS += -I$(BUILD)/gen

# Time zone table (docs/apps/clock.md): built from the vendored tzdata, no network needed, and linked in as
# read-only data by lib/tz_data.S, which finds it through -I$(BUILD)/gen.
PYTHON   ?= python3
TZ_TABLE := $(BUILD)/gen/tzdata.bin
$(TZ_TABLE): tools/mktz.py tools/tz-cities.txt third_party/tzdata/tzdata.zi
	@mkdir -p $(dir $@)
	$(PYTHON) tools/mktz.py -o $@
$(BUILD)/lib/tz_data.S.o: $(TZ_TABLE)

# Root certificates (docs/network/https.md): lib/ca_data.S links in data/ca/cacert.pem. The bundle that c3https carries,
# data/ca/roots.c3ca, is made from that file: a build in which the two differ fails.
CA_CHECKED := $(BUILD)/gen/ca.checked
$(CA_CHECKED): data/ca/cacert.pem data/ca/roots.c3ca tools/mkcabundle.py
	@mkdir -p $(dir $@)
	$(PYTHON) tools/mkcabundle.py --check data/ca
	@touch $@
$(BUILD)/lib/ca_data.S.o: data/ca/cacert.pem $(CA_CHECKED)
# The MT7601U driver carries its firmware (drivers/usb/usb_mt7601u_fw.c)
$(BUILD)/drivers/usb/usb_mt7601u_fw.c.o $(BUILD)/modules/obj/drivers/usb/usb_mt7601u_fw.c.o: third_party/firmware/mt7601u.bin

# The system's icons (sdk/include/appicon.h), packed from the pictures in gui/appicons; proc/atlas.c unpacks them
APPICONS_C := $(BUILD)/gen/appicons.c
APPICONS_DEPS := tools/genappicons.py sdk/tools/c3icon.py tools/atlaspack.py $(wildcard gui/appicons/*.png) $(wildcard rust/c3apps/src/bin/*/icon.png)
$(APPICONS_C): $(APPICONS_DEPS)
	@mkdir -p $(dir $@)
	$(PYTHON) tools/genappicons.py $@
$(BUILD)/gen/appicons.c.o: $(APPICONS_C)
	$(CC) $(CFLAGS) -c $< -o $@
# the same data as it is, with appicon_art(), for the host tests
APPICONS_HOST_C := $(BUILD)/gen/appicons_host.c
$(APPICONS_HOST_C): $(APPICONS_DEPS)
	@mkdir -p $(dir $@)
	$(PYTHON) tools/genappicons.py --plain $@

# Screen size of the GUI, fixed at build time (default 800x600): make GUI_W=1280 GUI_H=800.
# The stamp file changes only when the size does, so the display server is rebuilt exactly then.
GUI_W ?=
GUI_H ?=
# DESIGN_SAMPLE=1 makes the bar show the fixed values of the design boards instead of live ones. Only for
# comparing screenshots with tools/design/design-check.py; never set it for an image that is used.
DESIGN_SAMPLE ?=
GUI_SIZE := $(if $(GUI_W),-DGUI_W=$(GUI_W)) $(if $(GUI_H),-DGUI_H=$(GUI_H)) $(if $(DESIGN_SAMPLE),-DDESIGN_SAMPLE)
$(BUILD)/gui-size.stamp: FORCE
	@mkdir -p $(dir $@)
	@echo "$(GUI_SIZE)" | cmp -s - $@ || echo "$(GUI_SIZE)" > $@
# (compositor.c draws the desktop, splash.c the boot screen: both open the display; the Wi-Fi and Bluetooth services
# have the sample devices of the design boards)
GUI_SIZED := $(BUILD)/gui/compositor.c.o $(BUILD)/gui/splash.c.o $(BUILD)/kernel/wifi.c.o $(BUILD)/kernel/bluetooth.c.o
$(GUI_SIZED): CFLAGS += $(GUI_SIZE)
$(GUI_SIZED): $(BUILD)/gui-size.stamp

# A switch of the SoC (KEXEC=1, KEXEC_TEST_STUCK=1 and the like) or of the internal disks (DISK_INTERNAL_GRANT=1,
# DISK_INTERNAL_ERASE=1) changes flags or sources, which the timestamps of the sources do not show: whoever turns it
# off again must not get the old objects, and their code, back.
BUILD_CONFIG = $(SOC_CFLAGS) $(filter -DDISK_INTERNAL_%,$(CFLAGS)) | $(SOC_SRCS)$(if $(filter 1,$(AUDIO)), | AUDIO)$(if $(filter 1,$(MODULES)), | MODULES)
$(BUILD)/soc-config.stamp: FORCE
	@mkdir -p $(dir $@)
	@echo '$(BUILD_CONFIG)' | cmp -s - $@ || echo '$(BUILD_CONFIG)' > $@
$(OBJS) $(BUILD)/c3os.elf: $(BUILD)/soc-config.stamp

PYTHON  ?= python3
include tools/apps.mk
# Apps are user processes: their programs and the system image (user/), and the C libraries they link
include user/user.mk
include user/libssh.mk
ifeq ($(TEST),1)
# the test hooks also see what apps draw in their own processes (gui/test_hooks.c, sdk/user/lib/test_hook.c)
USER_CFLAGS += -DC3OS_TEST
CFLAGS      += -DC3OS_TEST_PROC
endif
# Installable apps: signed .c3pkg files (docs/packages/packages.md)
include tools/c3pkg/c3pkg.mk
include tools/kmod.mk
# make check: the type check before a push, and in CI
include tools/check.mk

FORCE:
.PHONY: FORCE

$(BUILD)/c3os.elf: $(OBJS) $(LDSCRIPT)
	$(CC) $(CFLAGS) $(LDFLAGS) $(OBJS) $(SOC_LIBS) $(ARCH_LIBS) -o $@
	$(SIZE) $@

$(BUILD)/c3os.bin: $(BUILD)/c3os.elf
	$(OBJCOPY) -O binary $< $@
	$(BIN_CHECK)

clean:
	rm -rf $(BUILD)

# SenFS library, senfs tool and their tests, built with the build machine's compiler into senfs/build/.
# Independent of SOC and of the OS image; see senfs/README.md.
senfs-test:
	$(MAKE) -C senfs test

# The documentation site from the Markdown files, in build-docs/site (docs/development/docs-site.md). Needs the tools of
# `make docs-tools` and Python 3; no part of the OS build uses them.
docs-tools:
	$(PYTHON) tools/docs.py tools

docs:
	$(PYTHON) tools/docs.py build

# the generated tables of docs/sdk/sdk-api.md, from the doc comments of the SDK
docs-api:
	$(PYTHON) tools/apidoc.py write

# the interface version must be looked at whenever a header of the interface changes (sdk/tools/abi-check.py)
abi-check:
	$(PYTHON) sdk/tools/abi-check.py

docs-check:
	$(PYTHON) tools/apidoc.py check
	$(PYTHON) tools/docs.py check

# Make an existing disk image DISK_MB large, its files kept (senfs/docs/senfs-tool.md section 2.1). Only run
# by name, with the virtual machine stopped. For an A/B disk: make disk-grow DISK=build/ab-disk.img. Refused when a
# system that could boot the disk cannot read a grown volume: the slots of an A/B disk, else KERNEL.
KERNEL ?= $(BUILD)/c3os.elf
disk-grow:
	$(MAKE) -C senfs tool BUILD=build
	$(PYTHON) tools/disk-grow.py --senfs senfs/build/senfs --kernel $(KERNEL) $(DISK) $(DISK_MB)M
# One file into or out of a disk image, with the virtual machine stopped:
#   make put FILE=<host file> [TO=/path]     make get FILE=/path [TO=<host file>]
put get:
	@test -n "$(FILE)" || { echo "usage: make $@ FILE=<path> [TO=<path>]"; exit 1; }
	@$(MAKE) -s -C senfs tool BUILD=build
	@$(PYTHON) tools/disk-file.py --senfs senfs/build/senfs $@ $(DISK) "$(FILE)" $(if $(TO),"$(TO)")
disk-grow-test:
	$(MAKE) -C senfs tool BUILD=build
	$(PYTHON) tools/disk-grow-test.py senfs/build/senfs

-include $(OBJS:.o=.d)

.PHONY: all clean abi-check senfs-test docs docs-tools docs-api docs-check disk-grow disk-grow-test put get
