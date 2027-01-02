# A/B system slots, signed update images and the stage loader (docs/system/updates.md).
#   make BUILD=build-arm64 ab          loader, signed system image and an A/B disk
#   make BUILD=build-arm64 qemu-ab     boot it through the loader (qemu-ab-nographic: no window)
#
# UPDATE_PUBKEY   file with the public key (64 hex digits) that updates must be signed with. It is
#                 baked into the loader and the kernel. Empty: a TEST key pair is generated in
#                 .test-keys/ (not in git) and used; such a build says so at every boot.
# UPDATE_SIGN_KEY private key file used to sign $(BUILD)/system.upd. Keep a release key out of the
#                 repository and pass its path here (or sign on another machine with tools/c3update.py).
# VERSION         X.Y.Z of the system (Makefile); a device refuses an image older than what it runs.
PYTHON          ?= python3
UPDATE_TEST_KEY := .test-keys/update-test-key
UPDATE_PUBKEY   ?=
ifeq ($(strip $(UPDATE_PUBKEY)),)
UPDATE_PUBFILE  := $(UPDATE_TEST_KEY).pub
UPDATE_SIGN_KEY ?= $(UPDATE_TEST_KEY)
UPDATE_KEYNOTE  := *** TEST signing key baked into this build - NOT FOR RELEASE (set UPDATE_PUBKEY) ***
else
UPDATE_PUBFILE  := $(UPDATE_PUBKEY)
UPDATE_SIGN_KEY ?=
UPDATE_KEYNOTE  := update public key: $(UPDATE_PUBKEY)
endif

$(UPDATE_TEST_KEY):
	$(PYTHON) tools/c3update.py keygen-test $(UPDATE_TEST_KEY)
$(UPDATE_TEST_KEY).pub: $(UPDATE_TEST_KEY)
	@test -f $@

PUBKEY_H := $(BUILD)/gen/update_pubkey.h
# UPDATE_SPARE_PUBKEY: public key files of spare keys, accepted as well (docs/system/updates.md)
UPDATE_SPARE_PUBKEY ?=
$(PUBKEY_H): $(UPDATE_PUBFILE) $(UPDATE_SPARE_PUBKEY) tools/c3update.py FORCE
	@mkdir -p $(dir $@)
	@echo "$(UPDATE_KEYNOTE)"
	@$(PYTHON) tools/c3update.py pubkey-header $(UPDATE_PUBFILE) $(addprefix --spare ,$(UPDATE_SPARE_PUBKEY)) > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

override SOC_CFLAGS += -I$(BUILD)/gen
$(BUILD)/lib/ab.c.o: $(PUBKEY_H)
# UPDATE_DEFS: -DUPDATE_DEV (allow "update apply --allow-downgrade"), -DUPDATE_TEST_BOOTFAIL (test image that cannot boot)
#              -DUPDATE_TEST_FAKECONSOLE (test image that is never healthy: its console service is ended again and
#              again while other tasks carry its names). Test images only: never set these for a system to be used.
$(BUILD)/kernel/update.c.o: CFLAGS += $(UPDATE_DEFS)

# ---- stage loader: a separate small program, linked above the system image's RAM ----
BOOT_SRCS   := soc/qemu-virt/boot/start.S soc/qemu-virt/boot/loader.c lib/ab.c lib/abboot.c sdk/lib/sha256.c \
               sdk/third_party/monocypher/monocypher.c sdk/third_party/monocypher/monocypher-ed25519.c
BOOT_OBJS   := $(patsubst %,$(BUILD)/boot/%.o,$(BOOT_SRCS))
# -mstrict-align: the loader runs with the MMU off, where unaligned accesses fault
BOOT_CFLAGS := -mcpu=cortex-a53+nocrc -mgeneral-regs-only -mstrict-align -mno-outline-atomics -fno-pic -fno-pie -Os -g \
               -ffreestanding -nostdlib -fno-common -ffunction-sections -fdata-sections -w \
               -Isdk/include -Iinclude -Iarch/arm64 -Isdk/arch/arm64 -Isoc/qemu-virt -Inet -Ithird_party/lwip/src/include -I$(BUILD)/gen -Isdk/third_party/monocypher

$(BUILD)/boot/%.c.o: %.c $(PUBKEY_H)
	@mkdir -p $(dir $@)
	$(CC) $(BOOT_CFLAGS) -c $< -o $@
$(BUILD)/boot/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(BOOT_CFLAGS) -c $< -o $@
$(BUILD)/c3boot.elf: $(BOOT_OBJS) soc/qemu-virt/boot/link.ld
	$(CC) $(BOOT_CFLAGS) -T soc/qemu-virt/boot/link.ld -Wl,--gc-sections -Wl,-z,max-page-size=4096 -static $(BOOT_OBJS) -lgcc -o $@

# ---- signed system image and A/B disk ----
$(BUILD)/system.upd: $(BUILD)/c3os.bin tools/c3update.py tools/c3version.py $(UPDATE_SIGN_KEY)
	@test -n "$(UPDATE_SIGN_KEY)" || { echo "set UPDATE_SIGN_KEY=<private key file> to sign the system image"; exit 1; }
	$(PYTHON) tools/c3update.py image --key $(UPDATE_SIGN_KEY) --version $(VERSION) --name "meoos-$(VERSION)+$$(cat $(BUILD_NUMBER_FILE))" -o $@ $<

AB_DISK ?= $(BUILD)/ab-disk.img
$(AB_DISK): | $(BUILD)/system.upd
	test -e $@ || $(PYTHON) tools/c3update.py disk -o $@ --size-mb $(DISK_MB) $(BUILD)/system.upd

# An existing disk is kept as it is, with its slot size: say so when that is smaller than new disks have
ab: $(BUILD)/c3boot.elf $(BUILD)/system.upd $(AB_DISK)
	@$(PYTHON) tools/c3update.py check-slots $(AB_DISK)

QEMU_AB_ARGS = $(QEMU_MACH) -smp $(QEMU_SMP) -m $(QEMU_MEM) -kernel $(BUILD)/c3boot.elf \
            -device ramfb -device virtio-keyboard-device -device virtio-tablet-device \
            -global virtio-mmio.force-legacy=false \
            -drive file=$(AB_DISK),if=none,format=raw,id=hd0 -device virtio-blk-device,drive=hd0 \
            $(QEMU_NET) $(QEMU_RNG)
qemu-ab: ab
	$(QEMU) $(QEMU_AB_ARGS) $(QEMU_WINDOW) -serial mon:stdio
qemu-ab-nographic: ab
	$(QEMU) $(QEMU_AB_ARGS) -display none -serial mon:stdio

.PHONY: ab qemu-ab qemu-ab-nographic
