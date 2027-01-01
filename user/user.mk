# User space: the C library for apps (libc3.a), the C sample apps and the system image.
# Included by the top-level Makefile. See docs/syscall-design.md.
#
#   user/lib/*.c, user/arch/$(ARCH)/crt0.S   -> $(BUILD)/user/libc3.a
#   user/tests/<name>.c                      -> test programs of the system call layer, only with TESTS=1
#   $(SYSAPPS)                               -> linked into the kernel image as /system/apps/<name>

# The flags of user programs are their own: USER_ARCH_CFLAGS, USER_ARCH_LDFLAGS and USER_RUSTFLAGS come from
# arch/$(ARCH)/arch.mk, never the kernel's ARCH_CFLAGS.
USER_CFLAGS := $(USER_ARCH_CFLAGS) $(OPT) -ffreestanding -nostdlib -MMD -MP -Wall -Wextra -Wno-unused-parameter \
               -ffunction-sections -fdata-sections -DC3_USER -Iuser/include -Iuser/arch/$(ARCH) -Iarch/$(ARCH) -Iinclude \
               $(if $(filter 1,$(AUDIO)),-DCONFIG_AUDIO)
USER_LDFLAGS := -static -nostdlib -Wl,-T,user/app.ld -Wl,--gc-sections $(USER_ARCH_LDFLAGS) -Wl,-u,_start \
                -Wl,--no-warn-rwx-segments

# the drawing library, the design's icons and the string/format code are the kernel's own sources, built for
# user space (a program links only the icons it uses: --gc-sections)
USER_SRCS := $(wildcard user/lib/*.c) lib/string.c lib/printf.c lib/sha256.c lib/md5.c lib/utf8.c lib/avatars.c lib/repo_list.c lib/driver_list.c gui/gfx.c gui/icons12.c lib/appicon.c \
             kernel/sandbox_core.c kernel/driver_missing.c user/arch/$(ARCH)/crt0.S $(wildcard user/arch/$(ARCH)/*.c) \
             third_party/monocypher/monocypher.c third_party/monocypher/monocypher-ed25519.c
USER_OBJS := $(patsubst %,$(BUILD)/user/%.o,$(USER_SRCS))
USER_LIB  := $(BUILD)/user/libc3.a

$(BUILD)/user/third_party/%.c.o: USER_CFLAGS += -w
$(BUILD)/user/lib/repo_list.c.o $(BUILD)/user/lib/driver_list.c.o: USER_CFLAGS += -Ithird_party/monocypher
$(BUILD)/user/kernel/driver_missing.c.o: USER_CFLAGS += -isystem include/libc
# the one file of the library on vector registers (user/lib/gfx_simd.c: NEON, SSE2 and AVX2 chosen at run time).
# Its 32-byte vectors pass only between always-inlined functions, so GCC's note on their calling convention is moot.
$(BUILD)/user/user/lib/gfx_simd.c.o: USER_CFLAGS := $(filter-out -mgeneral-regs-only,$(USER_CFLAGS)) -Wno-psabi

$(BUILD)/user/%.c.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD)/user/%.S.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_LIB): $(USER_OBJS)
	@rm -f $@
	$(CROSS)ar rcs $@ $^

# Test programs in C (user/tests): not apps (apps are Rust) and not in a normal image. `make TESTS=1` adds them;
# the test tools build such an image in a directory of their own (<build directory>-tests). A TEST=1 image has
# chello, linktest, confinetest and oldicons alone: the test suite needs a program that reads its standard input, one that makes
# the calls of docs/links-design.md and one that confines itself (tests/cases/41_sharing.py). dsptest is the probe
# of the sound tests (tools/audio-qemu-test.py): only with TESTS=1 and AUDIO=1 together.
USER_TESTS := $(filter-out dsptest,$(if $(TESTS),$(patsubst user/tests/%.c,%,$(wildcard user/tests/*.c)),$(if $(filter 1,$(TEST)),chello linktest confinetest oldicons) $(if $(filter 1,$(IGD_RENDER) $(IGD_RENDER_TEST)),gpurender))) \
              $(if $(TESTS),$(if $(filter 1,$(AUDIO)),dsptest))

# pietest is a program as other toolchains make them: static-PIE, no libc3, its own start. lowexec (linked at
# 1 MB) and needsinterp (names a dynamic linker) are the same object linked so that the loader refuses it;
# outloader names one outside the system, and testloader is what loadertest puts there. pie2mib and pie128m are
# pietest with segments aligned to 2 MB and 128 MB; outloader and testloader are linked with 2 MB too.
PIE_TESTS := $(if $(TESTS),pietest pie2mib pie128m lowexec lowfix needsinterp outloader testloader) $(if $(filter 1,$(TEST)),pietest)
USER_TESTS := $(sort $(USER_TESTS) $(PIE_TESTS))
$(BUILD)/user/user/tests/%.c.o: USER_CFLAGS += -Iuser/tests/arch/$(ARCH)
PIE_OBJ := $(BUILD)/user/user/tests/pietest.c.o
LOW_LINK := 0x100000       # below every place a program is loaded (include/mm.h)
LOADER_OBJ := $(BUILD)/user/user/tests/testloader.c.o
$(PIE_OBJ) $(LOADER_OBJ): USER_CFLAGS += -fpie -ftls-model=local-exec -fno-tree-loop-distribute-patterns   # no memset: no library
PIE_LINK = @mkdir -p $(dir $@) && $(CC) -nostdlib $(USER_ARCH_LDFLAGS) $(PIE_OBJ) -o $@
# lowfix is not position independent: linked where Linux toolchains put such a program, which the loader accepts
$(BUILD)/user/apps/lowfix.elf: $(BUILD)/user/user/tests/lowfix.c.o
	@mkdir -p $(dir $@)
	$(CC) -nostdlib $(USER_ARCH_LDFLAGS) $< -o $@ -static -Wl,-Ttext-segment=0x200000
$(BUILD)/user/apps/pietest.elf: $(PIE_OBJ)
	$(PIE_LINK) -Wl,-pie -Wl,--no-dynamic-linker -Wl,-z,relro
ALIGN_2MB := -Wl,-z,max-page-size=0x200000
$(BUILD)/user/apps/pie2mib.elf: $(PIE_OBJ)
	$(PIE_LINK) -Wl,-pie -Wl,--no-dynamic-linker -Wl,-z,relro $(ALIGN_2MB)
# 128 MB is only said in the headers: linked so, the file would be that large
$(BUILD)/user/apps/pie128m.elf: $(BUILD)/user/apps/pietest.elf tools/elf-align.py
	python3 tools/elf-align.py $< $@ 0x8000000
$(BUILD)/user/apps/lowexec.elf: $(PIE_OBJ)
	$(PIE_LINK) -static -Wl,-Ttext-segment=$(LOW_LINK) -Wl,--defsym=_DYNAMIC=$(LOW_LINK)
$(BUILD)/user/apps/needsinterp.elf: $(PIE_OBJ)
	$(PIE_LINK) -Wl,-pie -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1

$(BUILD)/user/apps/outloader.elf: $(PIE_OBJ)
	$(PIE_LINK) -Wl,-pie -Wl,--dynamic-linker=/data/codecs/loader-test/ld $(ALIGN_2MB)
$(BUILD)/user/apps/testloader.elf: $(LOADER_OBJ)
	@mkdir -p $(dir $@)
	$(CC) -nostdlib $(USER_ARCH_LDFLAGS) $< -o $@ -Wl,-pie -Wl,--no-dynamic-linker $(ALIGN_2MB)

$(BUILD)/user/apps/%.elf: $(BUILD)/user/user/tests/%.c.o $(USER_LIB) user/app.ld
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) $< $(USER_LIB) -lgcc -o $@

# ---- Rust apps: rust/c3apps/src/bin/<name>.rs -> one program each, linked against libc3.a ----
# Needs rustup's cargo with the target of the architecture (rustup target add $(RUST_TARGET), see arch.mk).
CARGO      ?= $(if $(wildcard $(HOME)/.cargo/bin/cargo),$(HOME)/.cargo/bin/cargo,cargo)
# one file per program, or one folder per app (tools/apps.mk)
RUST_APPS  := $(patsubst rust/c3apps/src/bin/%.rs,%,$(wildcard rust/c3apps/src/bin/*.rs)) $(FOLDER_APPS)
RUST_OUT   := $(BUILD)/rust/$(RUST_TARGET)/release
# Apps in a crate of their own, built further down; none on an architecture without USER_HF_RUST_TARGET
# playcheck and fpprobe are developer programs, in the image only with TESTS=1
# (an architecture may name the ones it has ported in USER_CRATE_APPS)
CRATE_APPS := $(if $(USER_HF_RUST_TARGET),$(filter $(or $(USER_CRATE_APPS),%),\
    music video wget awk software $(if $(TESTS),playcheck fpprobe)))
CRATE_FLAGS_awk := --features os
# ring (the cryptography of HTTPS in wget) includes <assert.h> and <string.h>, which a bare-metal gcc without a C
# library does not have (Homebrew's aarch64-elf-gcc): it gets the few declarations in include/libc.
CRATE_CFLAGS_wget := -ffreestanding -isystem $(abspath include/libc)
CRATE_CFLAGS_software := $(CRATE_CFLAGS_wget)
# DESIGN_SAMPLE=1: Software shows the apps of the design boards, to compare screenshots
CRATE_FLAGS_software := $(if $(DESIGN_SAMPLE),--features design-sample)
RUST_LINK  := -C link-arg=-T$(abspath user/app.ld) -C link-arg=-L$(abspath $(BUILD)/user) -C link-arg=-lc3 \
              -C link-arg=-u_start -C link-arg=--gc-sections $(USER_RUSTFLAGS)
# ONLY=<app> rebuilds that one program and keeps the others from the last full build in $(BUILD)
# (docs/build.md, "Working on one app"). It stops if code that apps and the kernel share changed since then.
ONLY ?=
APP_SHARED := include user lib rust/meokit rust/textfold rust/vcard rust/searchcore rust/keyvault rust/printkit rust/c3audio rust/c3https rust/pkgcore data/ca rust/c3apps/Cargo.toml
# its time is that of the start of the last full app build
APPS_BUILT := $(BUILD)/rust-all.stamp

# Cargo does not know about the C libraries and the linker script a program is linked with: they are only named
# in RUSTFLAGS, so it would keep the old program when one of them changes. $(call relink,...) then cleans the
# program's own package, so cargo links it again; its dependencies are kept. The stamp has the time of the
# start of the last link; the caller touches it after cargo has succeeded:
#     $(call relink,<stamp>,<cargo target directory>,<Rust target>,<Cargo.toml>)
#     ... cargo build ...
#     touch -r <stamp>.start <stamp>
LINK_INPUTS = $(USER_LIB) $(USER_SSH_LIB) user/app.ld
relink = { mkdir -p $(dir $(1)) && touch $(1).start && \
    if [ ! -e $(1) ] || [ -n "$$(find $(LINK_INPUTS) -newer $(1))" ]; then \
        PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(2) $(CARGO) clean --quiet --release --target $(3) \
            --manifest-path $(4) -p "$$(sed -n 's/^name *= *"\(.*\)"/\1/p' $(4) | head -1)"; \
    fi; }
# the stamp of the programs of rust/c3apps
APPS_LINKED := $(BUILD)/rust-linked.stamp

$(BUILD)/rust.stamp: FORCE $(USER_LIB) user/app.ld
ifeq ($(ONLY),)
	@touch $(APPS_BUILT).start
else
	@test -n "$(filter $(ONLY),$(RUST_APPS) $(CRATE_APPS) pdfrender video-decoder)" || { echo "ONLY=$(ONLY): no such app. Apps: $(RUST_APPS) $(CRATE_APPS) pdfrender"; exit 1; }
	@test -f $(APPS_BUILT) || { echo "ONLY=$(ONLY): build $(BUILD) once without ONLY first"; exit 1; }
	@changed=$$(find $(APP_SHARED) -type f -newer $(APPS_BUILT) | head -3); test -z "$$changed" || \
	    { echo "ONLY=$(ONLY): shared code changed, build once without ONLY:" $$changed; exit 1; }
	@test ! -e $(APPS_LINKED) || test -z "$$(find $(LINK_INPUTS) -newer $(APPS_LINKED))" || \
	    { echo "ONLY=$(ONLY): the C library or app.ld changed, build once without ONLY"; exit 1; }
endif
ifeq ($(ONLY),)
	@$(call relink,$(APPS_LINKED),$(abspath $(BUILD))/rust,$(RUST_TARGET),rust/c3apps/Cargo.toml)
endif
ifeq ($(filter $(ONLY),$(CRATE_APPS) pdfrender video-decoder),)
	PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(BUILD))/rust RUSTFLAGS="$(RUST_LINK)" \
	    $(CARGO) build --release $(if $(ONLY),--bin $(ONLY),--bins) --target $(RUST_TARGET) --manifest-path rust/c3apps/Cargo.toml
endif
	$(if $(ONLY),,@touch -r $(APPS_BUILT).start $(APPS_BUILT) && touch -r $(APPS_LINKED).start $(APPS_LINKED))
	@touch $@
$(patsubst %,$(RUST_OUT)/%,$(RUST_APPS)): $(BUILD)/rust.stamp ;
$(BUILD)/user/apps/%.elf: $(RUST_OUT)/%
	@mkdir -p $(dir $@)
	cp $< $@
# sandboxdemo is the probe of tools/sandbox-qemu-test.sh: in the image only when built with SANDBOX_DEMO=1
# uigallery and tabsdemo are widget samples for design checks: in the image only when built with UI_GALLERY=1
# spawnprobe tests c3apps::process: only with TESTS=1, like the C test programs it starts
RUST_SYSAPPS := $(filter-out $(if $(SANDBOX_DEMO),,sandboxdemo) $(if $(UI_GALLERY),,uigallery tabsdemo) $(if $(TESTS),,spawnprobe previewprobe mediaprobe $(FOLDER_TEST_APPS)) $(if $(filter 1,$(TEST)),,saveprobe droptest showprobe pickprobe),$(RUST_APPS))
SYSAPPS     += $(RUST_SYSAPPS)
SYSAPP_ELFS += $(patsubst %,$(BUILD)/user/apps/%.elf,$(RUST_SYSAPPS))

# ---- Rust apps in a crate of their own: rust/<name>/ -> one program, with the vector registers ----
# For an app that needs vector code or C libraries (its build.rs compiles them); it is not part of c3apps, so its
# libraries are neither built for nor linked into any other app. Built for USER_HF_RUST_TARGET: the kernel saves the
# FP/SIMD registers of every process (arch/$(ARCH)/trap.c, switch_user_state). It links the same libc3.a as the other
# apps: no function of that library takes or returns a floating-point number, so the two float ABIs never meet.
# The list is CRATE_APPS, above. With ONLY=<another app> the program of the last build is kept.
CRATE_APPS_OUT := $(BUILD)/rust-crates/$(USER_HF_RUST_TARGET)/release
# The empty C library of a hard-float target that asks for one (arch.mk)
$(BUILD)/user/nolibc/libc.a:
	@mkdir -p $(dir $@)
	$(CROSS)ar rcs $@

HF_CC_NAME = $(subst -,_,$(USER_HF_RUST_TARGET))
$(patsubst %,$(BUILD)/rust-%.stamp,$(CRATE_APPS)): $(BUILD)/rust-%.stamp: FORCE $(USER_LIB) user/app.ld $(USER_HF_LINK_DEPS)
	@test -d "$$(PATH="$(HOME)/.cargo/bin:$$PATH" rustc --print target-libdir --target $(USER_HF_RUST_TARGET))" || \
	    { echo "Missing Rust target for apps with vector code: rustup target add $(USER_HF_RUST_TARGET)" >&2; exit 1; }
	@test -n "$(ONLY)" -a "$(ONLY)" != "$*" || \
	    $(call relink,$(BUILD)/rust-$*.linked,$(abspath $(BUILD))/rust-crates,$(USER_HF_RUST_TARGET),rust/$*/Cargo.toml)
	test -n "$(ONLY)" -a "$(ONLY)" != "$*" || \
	PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(BUILD))/rust-crates RUSTFLAGS="$(RUST_LINK) $(USER_HF_RUSTFLAGS)" \
	    VIDEODEC_CC=$(CROSS)gcc CC_$(HF_CC_NAME)=$(CROSS)gcc AR_$(HF_CC_NAME)=$(CROSS)ar \
	    CFLAGS_$(HF_CC_NAME)="$(strip $(USER_HF_CFLAGS) $(CRATE_CFLAGS_$*))" $(CARGO) build --release $(CRATE_FLAGS_$*) --target $(USER_HF_RUST_TARGET) \
	    --manifest-path rust/$*/Cargo.toml
	@test -n "$(ONLY)" -a "$(ONLY)" != "$*" || touch -r $(BUILD)/rust-$*.linked.start $(BUILD)/rust-$*.linked
	@touch $@
$(patsubst %,$(BUILD)/user/apps/%.elf,$(CRATE_APPS)): $(BUILD)/user/apps/%.elf: $(BUILD)/rust-%.stamp
	@mkdir -p $(dir $@)
	cmp -s $(CRATE_APPS_OUT)/$* $@ || cp $(CRATE_APPS_OUT)/$* $@
SYSAPPS     += $(CRATE_APPS)
SYSAPP_ELFS += $(patsubst %,$(BUILD)/user/apps/%.elf,$(CRATE_APPS))

# ---- the PDF render helper: rust/pdfrender/ -> the one program built with std ----
# Its renderer needs std, so it is an ordinary static-PIE Linux program (docs/syscall-design.md, "Programs of other
# toolchains"): musl, no libc3. None on an architecture without USER_STD_RUST_TARGET. Rust does not make static-PIE
# programs for musl by itself, so musl's static-PIE start files are named here.
STD_APPS := $(if $(USER_STD_RUST_TARGET),pdfrender)
STD_APPS_OUT := $(BUILD)/rust-std/$(USER_STD_RUST_TARGET)/release
$(BUILD)/rust-std.stamp: FORCE
	@crt="$$(PATH="$(HOME)/.cargo/bin:$$PATH" rustc --print target-libdir --target $(USER_STD_RUST_TARGET))/self-contained"; \
	    test -f "$$crt/rcrt1.o" || { echo "Missing Rust target for the PDF helper: rustup target add $(USER_STD_RUST_TARGET)" >&2; exit 1; }; \
	    test -n "$(ONLY)" -a "$(ONLY)" != pdfrender || \
	    PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(BUILD))/rust-std \
	    RUSTFLAGS="-C linker=rust-lld -C relocation-model=pie -C link-self-contained=no -C link-arg=-pie \
	    -C link-arg=--no-dynamic-linker -C link-arg=-zmax-page-size=4096 -C link-arg=$$crt/rcrt1.o \
	    -C link-arg=$$crt/crti.o -C link-arg=$$crt/crtn.o -L $$crt" \
	    $(CARGO) build --release --target $(USER_STD_RUST_TARGET) --manifest-path rust/pdfrender/Cargo.toml
	@touch $@
$(patsubst %,$(BUILD)/user/apps/%.elf,$(STD_APPS)): $(BUILD)/user/apps/%.elf: $(BUILD)/rust-std.stamp
	@mkdir -p $(dir $@)
	cmp -s $(STD_APPS_OUT)/$* $@ || cp $(STD_APPS_OUT)/$* $@
SYSAPPS     += $(STD_APPS)
SYSAPP_ELFS += $(patsubst %,$(BUILD)/user/apps/%.elf,$(STD_APPS))

# ---- the decoder of the codec add-on: rust/video-decoder/ (docs/video.md, "The codec add-on") ----
# A glibc program that loads the user's copy of FFmpeg from /data/codecs. The build needs no file of glibc or FFmpeg:
# it is linked against stubs made of rust/video-decoder/stubs.txt. amd64 only.
ifeq ($(ARCH),x86_64)
DECODER_DIR  := /data/codecs/ffmpeg63/lib
DECODER_OUT  := $(BUILD)/video-decoder
DECODER_RUST := $(DECODER_OUT)/$(USER_HF_RUST_TARGET)/release/libvideo_decoder.a
DECODER_CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter $(USER_HF_CFLAGS) -ffreestanding -ffunction-sections \
                  -Wa,--noexecstack -isystem third_party/ffmpeg-headers -isystem rust/videodec/freestanding
$(BUILD)/video-decoder.stamp: FORCE
	@mkdir -p $(DECODER_OUT)/stubs
	@test -n "$(ONLY)" -a "$(ONLY)" != video-decoder || \
	    PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(DECODER_OUT)) RUSTFLAGS="-C relocation-model=static" \
	    $(CARGO) build --release --target $(USER_HF_RUST_TARGET) --manifest-path rust/video-decoder/Cargo.toml
	$(CC) $(DECODER_CFLAGS) -c rust/video-decoder/src/ff.c -o $(DECODER_OUT)/ff.o
	$(CC) -c rust/video-decoder/src/start.S -o $(DECODER_OUT)/start.o
	$(PYTHON) rust/video-decoder/stubs.py rust/video-decoder/stubs.txt $(DECODER_OUT)/stubs $(CROSS)
	$(CROSS)ld -o $(DECODER_OUT)/video-decoder -e _start -u main --gc-sections -z noexecstack -z now \
	    -z max-page-size=4096 -Ttext-segment=0x400000 --hash-style=gnu --build-id=none \
	    --dynamic-linker=$(DECODER_DIR)/ld-linux-x86-64.so.2 --disable-new-dtags -rpath $(DECODER_DIR) \
	    $(DECODER_OUT)/start.o $(DECODER_OUT)/ff.o $(DECODER_RUST) $(DECODER_OUT)/stubs/libavcodec.so.63 \
	    $(DECODER_OUT)/stubs/libavutil.so.61 $(DECODER_OUT)/stubs/libc.so.6
	@touch $@
$(BUILD)/user/apps/video-decoder.elf: $(BUILD)/video-decoder.stamp
	@mkdir -p $(dir $@)
	cmp -s $(DECODER_OUT)/video-decoder $@ || cp $(DECODER_OUT)/video-decoder $@
SYSAPPS     += video-decoder
SYSAPP_ELFS += $(BUILD)/user/apps/video-decoder.elf
endif

# ---- system apps updated on their own (docs/app-kernel-split.md) ----
# the kernel's list of them, with the versions of the factory copies
UPDATABLE_CONF := rust/c3apps/updatable.conf
UPDATABLE_INC  := $(BUILD)/gen/updatable.inc
# Updated copies are run only by a build with a release key (PKG_PUBKEY) or, for development, SYSAPP_TEST=1: a build
# without either trusts the test key of its build folder for packages, which must never give system rights.
SYSAPP_TEST ?=
# Both headers have this recipe (one run writes both, unchanged files are left alone): make sees a new time only for
# a file whose own recipe has run, and a switch of PKG_PUBKEY or SYSAPP_TEST changes updatable_on.h alone.
UPDATABLE_ON := $(BUILD)/gen/updatable_on.h
$(UPDATABLE_INC) $(UPDATABLE_ON): $(UPDATABLE_CONF) tools/sysapp.py FORCE
	@mkdir -p $(dir $@)
	@$(PYTHON) tools/sysapp.py table $(if $(strip $(PKG_PUBKEY))$(filter 1,$(SYSAPP_TEST)),--on) $(UPDATABLE_CONF) $(UPDATABLE_INC) $(UPDATABLE_ON)
$(UPDATABLE_ON): | $(UPDATABLE_INC)        # one run at a time
$(BUILD)/proc/sysupdate.c.o: $(UPDATABLE_INC) $(UPDATABLE_ON)
# make BUILD=... sysapp APP=<name> [ONLY=<name>] [SYSAPP_FLOOR=x.y.z]: the two signed files of one app, in $(BUILD)/sysapps/<name>/, for a
# system-app package. Signed with the vendor TEST key of this build unless SYSAPP_KEY names another.
SYSAPP_KEY ?= $(BUILD)/keys/pkg-test-vendor.key
sysapp: $(BUILD)/sysimg/$(APP).elf $(SYSAPP_KEY)
	$(PYTHON) tools/sysapp.py sign --conf $(UPDATABLE_CONF) --key $(SYSAPP_KEY) \
	    --arch $(firstword $(subst -, ,$(RUST_TARGET))) --id $(APP) $(if $(SYSAPP_FLOOR),--floor $(SYSAPP_FLOOR)) $< $(BUILD)/sysapps/$(APP)
.PHONY: sysapp

# ---- the system image: stripped programs linked into the kernel ----
SYSAPPS      += $(USER_TESTS)
SYSAPP_ELFS  += $(patsubst %,$(BUILD)/user/apps/%.elf,$(USER_TESTS))
# What the programs depend on besides their sources: a build reuses programs only with the same values
APPS_OPTIONS = $(RUST_TARGET) OPT=$(OPT) TESTS=$(TESTS) TEST=$(TEST) AUDIO=$(AUDIO) \
               SANDBOX_DEMO=$(SANDBOX_DEMO) UI_GALLERY=$(UI_GALLERY) DESIGN_SAMPLE=$(DESIGN_SAMPLE) \
               $(USER_ARCH_CFLAGS) $(USER_ARCH_LDFLAGS) $(USER_RUSTFLAGS)
# APPS_FROM=<build directory> takes the programs of an earlier full build instead of building them, for work on the
# kernel (docs/build.md, "Kernel changes"). tools/appreuse.py refuses when this tree would build them otherwise.
APPS_FROM ?=
ifeq ($(APPS_FROM),)
SYSIMG_DIR := $(BUILD)/sysimg
else
ifneq ($(ONLY),)
$(error APPS_FROM= builds no program, so it cannot be combined with ONLY=)
endif
SYSIMG_DIR := $(BUILD)/reused
ifneq ($(MAKECMDGOALS),clean)
APPS_REUSED := $(shell $(PYTHON) tools/appreuse.py check --from "$(APPS_FROM)" --to $(SYSIMG_DIR) --options "$(APPS_OPTIONS)")
ifneq ($(firstword $(APPS_REUSED)),ok)
$(error APPS_FROM=$(APPS_FROM) cannot be used)
endif
override SYSAPPS := $(wordlist 2,$(words $(APPS_REUSED)),$(APPS_REUSED))
override SYSAPP_ELFS :=
$(info APPS_FROM=$(APPS_FROM): $(words $(SYSAPPS)) programs reused, none built)
endif
endif
SYSIMG_FILES  = $(patsubst %,$(SYSIMG_DIR)/%.elf,$(SYSAPPS))
# The list of files in the image, rewritten only when it changes: a program that leaves the list (a build without
# TESTS=1, a removed app) or comes from elsewhere (APPS_FROM) makes no file newer by itself.
SYSIMG_LIST   = $(BUILD)/sysimg.list
$(BUILD)/sysimg.list: FORCE
	@mkdir -p $(dir $@)
	@echo '$(SYSIMG_FILES)' | cmp -s - $@ || echo '$(SYSIMG_FILES)' > $@

# What the programs of a full build were made of, for a later APPS_FROM=. A build with ONLY= leaves programs that
# are out of date, so it removes the record.
ifeq ($(APPS_FROM),)
$(BUILD)/c3os.elf: | $(BUILD)/apps.manifest
$(BUILD)/apps.manifest: FORCE $(SYSIMG_FILES)
ifeq ($(ONLY),)
	@$(PYTHON) tools/appreuse.py write --build $(BUILD) --options "$(APPS_OPTIONS)" --newest $(APPS_BUILT) --program $(SYSAPPS)
else
	@rm -f $@
endif
endif

$(BUILD)/sysimg/%.elf: $(BUILD)/user/apps/%.elf
	@mkdir -p $(dir $@)
	$(CROSS)strip -s $< -o $@

$(BUILD)/sysimg.S: $(SYSIMG_FILES) $(SYSIMG_LIST) tools/mksysimg.py
	$(PYTHON) tools/mksysimg.py $@ $(SYSIMG_FILES)

$(BUILD)/sysimg.o: $(BUILD)/sysimg.S
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/c3os.elf: $(BUILD)/sysimg.o
SOC_LIBS += $(BUILD)/sysimg.o

-include $(USER_OBJS:.o=.d)
-include $(wildcard $(BUILD)/user/user/tests/*.d)
.SECONDARY:
