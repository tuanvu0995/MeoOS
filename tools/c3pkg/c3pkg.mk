# Installable apps (docs/packages/packages.md). Included by the top-level Makefile.
#
#   make BUILD=<dir> pkg APP=<name>        build rust/pkg-samples/<name> (or APP_DIR=<any app dir>) into
#                                          $(BUILD)/pkgs/<id>.c3pkg, signed with the package key
#   make BUILD=<dir> pkg-disk APP=<name>   also copy it to /data/inbox/<id>.c3pkg on the data disk image $(DISK)
#                                          (the virtual machine must not be running); then: pkg install /data/inbox/<id>.c3pkg
#   make BUILD=<dir> pkg-test-samples      two test packages of hello-pkg with a restricted permission: signed with the
#                                          vendor's TEST key ($(BUILD)/pkgs/meo-hello.c3pkg, may be installed) and with a
#                                          third party's ($(BUILD)/pkgs/hello-restricted.c3pkg, must be refused)
#   make BUILD=<dir> pkg-test              host tests: the format checks and the command line of sdk/tools/c3pkg.py
#
# Keys. By default three TEST key pairs are made on the build machine: the private halves stay in $(BUILD)/keys (never in
# the repository), the public halves are compiled into the image. For a release build keep the private key somewhere safe and
# give only the public key:   make PKG_PUBKEY=<64 hex digits>      (packages: make pkg PKG_KEY=<private key file>)
PKG_TOOL    := $(PYTHON) sdk/tools/c3pkg.py
PKG_KEY     ?= $(BUILD)/keys/pkg-test.key
PKG_KEYINC  := $(BUILD)/gen/pkg_keys.inc
PKG_ARCH    ?= $(firstword $(subst -, ,$(RUST_TARGET)))
HOSTCC      ?= cc
CFLAGS      += -I$(BUILD)/gen

# The second test key stands for another publisher: tools/c3pkg/qemu_test.py checks that an update signed with it is
# refused.
PKG_TEST_KEYS := $(BUILD)/keys/pkg-test.key $(BUILD)/keys/pkg-test2.key
# The third stands for the OS vendor. The two above are third parties, so "make pkg" makes an ordinary app.
PKG_TEST_VENDOR_KEY := $(BUILD)/keys/pkg-test-vendor.key
$(PKG_TEST_KEYS) $(PKG_TEST_VENDOR_KEY):
	@mkdir -p $(dir $@)
	@$(PKG_TOOL) keygen $@ > /dev/null
	@echo "pkg: made a TEST signing key in $@ (never use it for a release)"

# Always run: keyinc leaves the file alone when nothing changed, and a missing key file is made here (the top-level
# Makefile declares .SECONDARY, so a missing prerequisite alone would not cause this rule to run).
# The keys are prerequisites too, so that a parallel build makes each of them in one place only.
$(PKG_KEYINC): FORCE $(if $(PKG_PUBKEY),,$(PKG_TEST_KEYS) $(PKG_TEST_VENDOR_KEY))
ifeq ($(PKG_PUBKEY),)
	@for k in $(PKG_TEST_KEYS) $(PKG_TEST_VENDOR_KEY); do test -f $$k || $(MAKE) --no-print-directory BUILD=$(BUILD) $$k || exit 1; done
	@$(PKG_TOOL) keyinc $@ "TEST key - not for release" $$(for k in $(PKG_TEST_KEYS); do $(PKG_TOOL) pubkey $$k; done) \
	  vendor:$$($(PKG_TOOL) pubkey $(PKG_TEST_VENDOR_KEY))
else
	@$(PKG_TOOL) keyinc $@ "release key" vendor:$(PKG_PUBKEY)
endif
$(BUILD)/kernel/pkg_keys.c.o: $(PKG_KEYINC)

# The MeoOS repository, the only one drivers are offered from (docs/drivers/missing-drivers.md): its address, an https one or,
# for tests, a folder of the machine; and the public key of its driver list, by default the vendor's.
DRIVER_REPO        ?=
DRIVER_REPO_PUBKEY ?= $(PKG_PUBKEY)
DRIVER_REPO_INC    := $(BUILD)/gen/driver_repo.inc
$(DRIVER_REPO_INC): FORCE $(if $(DRIVER_REPO_PUBKEY),,$(PKG_TEST_VENDOR_KEY))
	@$(PKG_TOOL) repoinc $@ "$(DRIVER_REPO)" $(or $(DRIVER_REPO_PUBKEY),$$($(PKG_TOOL) pubkey $(PKG_TEST_VENDOR_KEY)))
$(BUILD)/user/user/lib/drivers.c.o: $(DRIVER_REPO_INC)
$(BUILD)/user/user/lib/drivers.c.o: USER_CFLAGS += -I$(BUILD)/gen

# The format checks and error texts are one source for the kernel, the host tests and the C library for apps

# ---- the packages of the system image that are not installed: /system/packages (sdk/include/pkg.h) ----
# One folder per package in languages/: package.conf (id, name, version) and language.conf. A new folder is all it
# takes. They are signed with a vendor key: the TEST key of this build, or, for a release build (PKG_PUBKEY), the
# private key given as LANG_PKG_KEY=<file>; a release build without it ships none.
LANG_PKG_KEY  ?= $(if $(PKG_PUBKEY),,$(PKG_TEST_VENDOR_KEY))
LANG_PKG_DIRS := $(if $(LANG_PKG_KEY),$(sort $(wildcard languages/lang-*)))
SHIPPED_PKGS  := $(patsubst languages/%,$(BUILD)/pkgs/system/%.c3pkg,$(LANG_PKG_DIRS))

$(SHIPPED_PKGS): $(BUILD)/pkgs/system/%.c3pkg: languages/%/package.conf languages/%/language.conf sdk/tools/c3pkg.py $(LANG_PKG_KEY)
	@mkdir -p $(dir $@)
	$(PKG_TOOL) build --key $(LANG_PKG_KEY) --arch $(PKG_ARCH) --conf languages/$*/package.conf \
	  --data languages/$*/language.conf -o $@

# languages/ itself: its time changes when a folder comes or goes
$(BUILD)/syspkg.S: $(SHIPPED_PKGS) languages tools/mksysimg.py
	$(PYTHON) tools/mksysimg.py --packages $@ $(SHIPPED_PKGS)

$(BUILD)/syspkg.o: $(BUILD)/syspkg.S
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/c3os.elf: $(BUILD)/syspkg.o
SOC_LIBS += $(BUILD)/syspkg.o

# ---- the pinned lists of the codec add-on (docs/packages/codecs.md), compiled into the kernel: kernel/pkg_codecs.c ----
# Only names and checksums of Debian's files; nothing of Debian is in the repository or in the image. An
# architecture without a list gets an empty one: the add-on is then not offered.
CODECS_ARCH := $(if $(findstring x86_64,$(RUST_TARGET)),amd64,arm64)
CODECS_LIST := $(wildcard codecs/ffmpeg63-$(CODECS_ARCH).list)
CODECS_GST_LIST := $(wildcard codecs/gstlibav-$(CODECS_ARCH).list)

# $(call codecs-symbol,<symbol>,<file or empty>): the file's bytes between <symbol> and <symbol>_end
codecs-symbol = .global $(1)\n$(1):\n$(if $(2),.incbin "$(abspath $(2))"\n,).global $(1)_end\n$(1)_end:\n

$(BUILD)/codecs-list.S: $(CODECS_LIST) $(CODECS_GST_LIST) tools/c3pkg/c3pkg.mk
	@mkdir -p $(dir $@)
	@printf '.section .rodata\n$(call codecs-symbol,codecs_list,$(CODECS_LIST))$(call codecs-symbol,codecs_gst_list,$(CODECS_GST_LIST))' > $@

$(BUILD)/codecs-list.o: $(BUILD)/codecs-list.S
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/c3os.elf: $(BUILD)/codecs-list.o
SOC_LIBS += $(BUILD)/codecs-list.o

# ---- building a package from a Rust app ----
APP_DIR  ?= rust/pkg-samples/$(APP)
APP_ID    = $(shell sed -n 's/^id *= *//p' $(APP_DIR)/package.conf)
APP_ELF   = $(BUILD)/pkgs/target/$(RUST_TARGET)/release/$(APP)
# An app is linked like the system's own Rust apps: sdk/user/app.ld and the C library for apps (user/user.mk)

pkg: $(PKG_KEY) $(USER_LIB) $(USER_SSH_LIB)
	@test -n "$(APP)" -a -f $(APP_DIR)/package.conf || { echo "usage: make pkg APP=<name>   (needs $(APP_DIR)/package.conf)"; exit 1; }
	@$(call relink,$(BUILD)/pkgs/$(APP).linked,$(abspath $(BUILD))/pkgs/target,$(RUST_TARGET),$(APP_DIR)/Cargo.toml)
	PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(BUILD))/pkgs/target \
	  RUSTFLAGS="$(RUST_LINK) -C strip=symbols" \
	  $(CARGO) build --release --target $(RUST_TARGET) --manifest-path $(APP_DIR)/Cargo.toml
	@touch -r $(BUILD)/pkgs/$(APP).linked.start $(BUILD)/pkgs/$(APP).linked
	$(PKG_TOOL) build --key $(PKG_KEY) --arch $(PKG_ARCH) --conf $(APP_DIR)/package.conf --elf $(APP_ELF) \
	  --files $(APP_DIR)/files -o $(BUILD)/pkgs/$(APP_ID).c3pkg

# $(call test_sample,<id>,<signing key>): hello-pkg under another id, built with the feature "restricted"
define test_sample
	@test -f $(2) || $(MAKE) --no-print-directory BUILD=$(BUILD) $(2)
	@$(call relink,$(BUILD)/pkgs/$(1).linked,$(abspath $(BUILD))/pkgs/target-$(1),$(RUST_TARGET),rust/pkg-samples/hello-pkg/Cargo.toml)
	PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(BUILD))/pkgs/target-$(1) PKG_ID=$(1) \
	  RUSTFLAGS="$(RUST_LINK) -C strip=symbols" \
	  $(CARGO) build --release --features restricted --target $(RUST_TARGET) --manifest-path rust/pkg-samples/hello-pkg/Cargo.toml
	@touch -r $(BUILD)/pkgs/$(1).linked.start $(BUILD)/pkgs/$(1).linked
	sed -e 's/^id *=.*/id = $(1)/' -e 's/^name *=.*/name = $(1)/' -e 's|^icon *= *|icon = $(abspath rust/pkg-samples/hello-pkg)/|' \
	  rust/pkg-samples/hello-pkg/package.conf > $(BUILD)/pkgs/$(1).conf
	$(PKG_TOOL) build --key $(2) --arch $(PKG_ARCH) --conf $(BUILD)/pkgs/$(1).conf \
	  --elf $(BUILD)/pkgs/target-$(1)/$(RUST_TARGET)/release/hello-pkg --files rust/pkg-samples/hello-pkg/files -o $(BUILD)/pkgs/$(1).c3pkg
endef

pkg-test-samples: $(USER_LIB) $(USER_SSH_LIB)
	@mkdir -p $(BUILD)/pkgs
	$(call test_sample,meo-hello,$(PKG_TEST_VENDOR_KEY))
	$(call test_sample,hello-restricted,$(BUILD)/keys/pkg-test.key)

$(BUILD)/host/lfsput: tools/c3pkg/lfsput.c third_party/littlefs/lfs.c third_party/littlefs/lfs_util.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -w -Ithird_party/littlefs -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_ASSERT $^ -o $@

# The tool that writes into the disk image must match the file system of the image (FS, top-level Makefile)
ifeq ($(FS),littlefs)
pkg-disk: pkg $(BUILD)/host/lfsput $(DISK)
	$(BUILD)/host/lfsput $(DISK) $(BUILD)/pkgs/$(APP_ID).c3pkg /data/inbox/$(APP_ID).c3pkg
else
pkg-disk: pkg senfs-tool $(DISK)
	senfs/build/senfs ls $(DISK) >/dev/null 2>&1 || senfs/build/senfs mkfs $(DISK)
	senfs/build/senfs put --parents $(DISK) $(BUILD)/pkgs/$(APP_ID).c3pkg /data/inbox/$(APP_ID).c3pkg
endif
senfs-tool:
	$(MAKE) -C senfs BUILD=build tool           # not the image's BUILD, which make would pass on

pkg-test: $(BUILD)/gen/appicons_host.c
	@mkdir -p $(BUILD)/host
	$(HOSTCC) -O1 -g -Wall -Wextra -fsanitize=address,undefined -DAPPICON_NO_DRAW -Itools/c3pkg/hostinc -Isdk/include -Iinclude -Isdk/third_party/monocypher sdk/kernel/pkg_format.c sdk/lib/appicon.c $(BUILD)/gen/appicons_host.c sdk/lib/sha256.c sdk/third_party/monocypher/monocypher.c tools/c3pkg/format_test.c -o $(BUILD)/host/format_test
	$(BUILD)/host/format_test
	$(PYTHON) tools/c3pkg/cli_test.py
	$(HOSTCC) -O1 -g -Wall -Wextra -fsanitize=address,undefined -Itools/c3pkg/hostinc -Isdk/include -Iinclude -Isdk/third_party/monocypher sdk/lib/repo_list.c sdk/lib/sha256.c \
	  sdk/third_party/monocypher/monocypher.c sdk/third_party/monocypher/monocypher-ed25519.c tools/c3pkg/repo_test.c -o $(BUILD)/host/repo_test
	$(PYTHON) tools/c3pkg/repo_test.py $(BUILD)/host/repo_test
	$(HOSTCC) -O1 -g -Wall -Wextra -fsanitize=address,undefined -Itools/c3pkg/hostinc -Isdk/include -Iinclude -Isdk/third_party/monocypher sdk/lib/driver_list.c sdk/lib/repo_list.c \
	  sdk/lib/sha256.c sdk/third_party/monocypher/monocypher.c sdk/third_party/monocypher/monocypher-ed25519.c tools/c3pkg/driver_list_test.c -o $(BUILD)/host/driver_list_test
	$(PYTHON) tools/c3pkg/driver_list_test.py $(BUILD)/host/driver_list_test

.PHONY: senfs-tool pkg pkg-disk pkg-test pkg-test-samples
