# The check to run before every push, and the first step of CI (docs/development/ci.md): `make check`.
# It compiles and type checks without linking an image, for amd64 with every test switch on, into its own build
# directory. make and cargo redo only what changed, so after the first run it takes seconds.
CHECK_SOC   ?= qemu-pc
CHECK_BUILD ?= build-check
CHECK_BASE  ?= origin/main
CHECK_JOBS  ?= $(or $(JOBS),$(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4))
# Crates whose sources are already as `cargo fmt` writes them: they have to stay so. Add a crate here in the
# change that formats it.
FMT_CRATES  := archive calcore song-helper textfold thumbs-helper

check:
	@base=$$(git merge-base HEAD $(CHECK_BASE) 2>/dev/null) || { echo "check: no $(CHECK_BASE) to compare with"; exit 1; }; \
	    git diff --check $$base -- . ':!third_party' ':!*.patch'
	@PATH="$(HOME)/.cargo/bin:$$PATH"; set -e; for c in $(FMT_CRATES); do cargo fmt --check --manifest-path rust/$$c/Cargo.toml; done
	@$(MAKE) --no-print-directory abi-check
	+@$(MAKE) --no-print-directory -j$(CHECK_JOBS) SOC=$(CHECK_SOC) BUILD=$(CHECK_BUILD) TEST_IMAGE=1 check-c check-rust
	@echo "check: passed"

# every object of the kernel, the driver modules and the libraries for apps, and the C test programs
check-c: $(OBJS) $(foreach d,$(if $(filter 1,$(MODULES)),$(MODULE_DRIVERS)),$(KMOD_OBJS_$(d))) $(USER_OBJS) \
         $(USER_SSH_OBJS) $(patsubst %,$(BUILD)/user/user/tests/%.c.o,$(filter-out $(PIE_TESTS),$(USER_TESTS)))

CHECK_CARGO = PATH="$(HOME)/.cargo/bin:$$PATH" CARGO_TARGET_DIR=$(abspath $(BUILD))/check-rust $(CARGO) check --release

# one app in a crate of its own, with the environment its build needs (user/user.mk): build scripts compile C
define CHECK_CRATE
	+VIDEODEC_CC=$(CROSS)gcc CC_$(HF_CC_NAME)=$(CROSS)gcc AR_$(HF_CC_NAME)=$(CROSS)ar \
	    CFLAGS_$(HF_CC_NAME)="$(strip $(USER_HF_CFLAGS) $(CRATE_CFLAGS_$(1)))" \
	    $(CHECK_CARGO) $(CRATE_FLAGS_$(1)) --target $(USER_HF_RUST_TARGET) --manifest-path rust/$(1)/Cargo.toml

endef

check-rust:
	+$(CHECK_CARGO) --bins --target $(RUST_TARGET) --manifest-path rust/c3apps/Cargo.toml
	$(foreach a,$(CRATE_APPS),$(call CHECK_CRATE,$(a)))
	$(if $(STD_APPS),+$(CHECK_CARGO) --target $(USER_STD_RUST_TARGET) --manifest-path rust/pdfrender/Cargo.toml)
	$(if $(DECODER_RUST),+$(CHECK_CARGO) --target $(USER_HF_RUST_TARGET) --manifest-path rust/video-decoder/Cargo.toml)
	$(if $(DECODER_RUST),$(CC) $(DECODER_CFLAGS) -fsyntax-only rust/video-decoder/src/ff.c)
	+set -e; for m in rust/pkg-samples/*/Cargo.toml; do $(CHECK_CARGO) --target $(RUST_TARGET) --manifest-path $$m; done

.PHONY: check check-c check-rust
