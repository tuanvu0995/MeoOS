# Loadable driver modules (docs/drivers/driver-modules.md): with MODULES=1 the drivers in MODULE_DRIVERS (Makefile) are not
# linked into the kernel. Each becomes a signed file $(BUILD)/modules/<name>.kmod.
ifeq ($(MODULES),1)
# Signed with a vendor key, like the packages of the system image: the TEST key of this build, or the private key
# given with a release build (PKG_PUBKEY).
KMOD_KEY ?= $(LANG_PKG_KEY)
ifeq ($(KMOD_KEY),)
$(error MODULES=1 with PKG_PUBKEY needs the private vendor key: KMOD_KEY=<file>; MODULES= links these drivers into the kernel instead)
endif
KMOD_DIR   := $(BUILD)/modules
KMOD_IFACE := $(BUILD)/gen/kmod_interface.c
KMOD_FILES := $(MODULE_DRIVERS:%=$(KMOD_DIR)/%.kmod)
# PKG_ARCH_X86_64 (sdk/include/pkg.h)
KMOD_ARCH  := 2

# What a module may rely on: the text of every header the exported functions come from, macros included
$(BUILD)/gen/kmod_interface.i: kernel/module_exports.c $(BUILD)/soc-config.stamp | $(VERSION_H)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -E -P -dD -MF $@.d -MT $@ $< -o $@
$(KMOD_IFACE): $(BUILD)/gen/kmod_interface.i tools/kmod.py
	$(PYTHON) tools/kmod.py interface $< $@
$(BUILD)/gen/kmod_interface.o: $(KMOD_IFACE)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/c3os.elf: $(BUILD)/gen/kmod_interface.o
SOC_LIBS += $(BUILD)/gen/kmod_interface.o

$(KMOD_DIR)/obj/%.c.o: %.c $(BUILD)/soc-config.stamp | $(VERSION_H)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DC3_MODULE -c $< -o $@

# $(1): name; its sources are <name>.c and <name>_*.c in drivers/ or KMOD_PATH_<name>, or KMOD_LIST_<name> (Makefile)
define KMOD_RULE
KMOD_OBJS_$(1) := $$(patsubst %,$(KMOD_DIR)/obj/%.o,$$(call KMOD_SRCS,$(1)))
$(KMOD_DIR)/$(1).kmod: $$(KMOD_OBJS_$(1)) $(KMOD_IFACE) $(VERSION_H) tools/kmod.py tools/kmod.ld $(KMOD_KEY)
	$(PYTHON) tools/kmod.py headers --name $(1) $(BUILD)/gen/kmod_interface.i.d $$(KMOD_OBJS_$(1):.o=.d)
	$(CROSS)ld -r -T tools/kmod.ld $$(KMOD_OBJS_$(1)) -o $(KMOD_DIR)/obj/$(1).o
	$(PYTHON) tools/kmod.py build --name $(1) --version $(VERSION_NUMBER) --arch $(KMOD_ARCH) --interface $(KMOD_IFACE) \
	  --exports $(BUILD)/gen/kmod_interface.i --key $(KMOD_KEY) \
	  -o $$@ $(KMOD_DIR)/obj/$(1).o
-include $$(KMOD_OBJS_$(1):.o=.d)
endef
$(foreach d,$(MODULE_DRIVERS),$(eval $(call KMOD_RULE,$(d))))
-include $(BUILD)/gen/kmod_interface.i.d

# all of them in the system image: module_shipped (include/kmod.h)
$(BUILD)/kmods.S: $(KMOD_FILES) tools/mksysimg.py
	$(PYTHON) tools/mksysimg.py --modules $@ $(KMOD_FILES)
$(BUILD)/kmods.o: $(BUILD)/kmods.S
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/c3os.elf: $(BUILD)/kmods.o
SOC_LIBS += $(BUILD)/kmods.o

.PHONY: modules
modules: $(KMOD_FILES)

# Changed and faulty modules for tools/module-qemu-test.py: tests/kmod/<driver>/<variant>.c, each the driver's
# first source file with another start function (tests/kmod/variant.h), and the driver's other files as they are.
# They need no new kernel, which is what the test shows.
# Some of them crash on purpose, so they are signed with the TEST key of this build and no other: a kernel with a
# release key must never accept one.
ifeq ($(KMOD_KEY)|$(PKG_PUBKEY),$(PKG_TEST_VENDOR_KEY)|)
# newer than the image's, or they would not be used
KMOD_TEST_VERSION := $(shell expr $(VERSION_NUMBER) + 1)
KMOD_TESTS := $(patsubst tests/kmod/%.c,$(KMOD_DIR)/test/%.kmod,$(wildcard $(MODULE_DRIVERS:%=tests/kmod/%/*.c)))
# and a driver of its own, for a device and with a name this system does not know
KMOD_TESTS += $(patsubst tests/kmod/%.c,$(KMOD_DIR)/test/%.kmod,$(wildcard tests/kmod/edu/*.c))
# $(1): the driver's name
define KMOD_TEST_RULE
$(KMOD_DIR)/test/$(1)/%.kmod: tests/kmod/$(1)/%.c tests/kmod/variant.h $$(KMOD_OBJS_$(1)) $(KMOD_IFACE) $(VERSION_H) tools/kmod.py tools/kmod.ld $(KMOD_KEY)
	@mkdir -p $$(dir $$@)
	$(CC) $(CFLAGS) -DC3_MODULE -DVARIANT_SOURCE='"../../$$(firstword $$(call KMOD_SRCS,$(1)))"' -c $$< -o $$(@:.kmod=.c.o)
	$(CROSS)ld -r -T tools/kmod.ld $$(@:.kmod=.c.o) $$(wordlist 2,99,$$(KMOD_OBJS_$(1))) -o $$(@:.kmod=.o)
	$(PYTHON) tools/kmod.py build --name $(1) --version $(KMOD_TEST_VERSION) --arch $(KMOD_ARCH) --interface $(KMOD_IFACE) \
	  --exports $(BUILD)/gen/kmod_interface.i --key $(KMOD_KEY) \
	  -o $$@ $$(@:.kmod=.o)
endef
$(foreach d,$(MODULE_DRIVERS),$(eval $(call KMOD_TEST_RULE,$(d))))
$(KMOD_DIR)/test/edu/%.kmod: tests/kmod/edu/%.c $(KMOD_IFACE) $(VERSION_H) tools/kmod.py tools/kmod.ld $(KMOD_KEY)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DC3_MODULE -c $< -o $(@:.kmod=.c.o)
	$(CROSS)ld -r -T tools/kmod.ld $(@:.kmod=.c.o) -o $(@:.kmod=.o)
	$(PYTHON) tools/kmod.py build --name $(or $(filter second rtl8139,$*),edu) --version $(KMOD_TEST_VERSION) --arch $(KMOD_ARCH) --interface $(KMOD_IFACE) \
	  --exports $(BUILD)/gen/kmod_interface.i --key $(KMOD_KEY) \
	  -o $@ $(@:.kmod=.o)
ifneq ($(filter intel_gpu,$(MODULE_DRIVERS)),)
# GPU drivers without a GPU (tools/gpu-lost-test.py, tools/gpu-window-test.py, tools/graphics-package-test.py): only this kernel exports what a GPU driver needs
KMOD_TESTS += $(KMOD_DIR)/test/fakegpu/works.kmod $(KMOD_DIR)/test/fakegpu/late.kmod $(KMOD_DIR)/test/fakegpu/flips.kmod $(KMOD_DIR)/test/fakegpu/share.kmod
$(KMOD_DIR)/test/fakegpu/%.kmod: tests/kmod/fakegpu/%.c tests/kmod/fakegpu/fakegpu.h $(KMOD_IFACE) $(VERSION_H) tools/kmod.py tools/kmod.ld $(KMOD_KEY)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DC3_MODULE -c $< -o $(@:.kmod=.c.o)
	$(CROSS)ld -r -T tools/kmod.ld $(@:.kmod=.c.o) -o $(@:.kmod=.o)
	$(PYTHON) tools/kmod.py build --name fakegpu --version $(KMOD_TEST_VERSION) --arch $(KMOD_ARCH) --interface $(KMOD_IFACE) \
	  --exports $(BUILD)/gen/kmod_interface.i --key $(KMOD_KEY) \
	  -o $@ $(@:.kmod=.o)
endif
.PHONY: module-tests
module-tests: $(KMOD_TESTS)
else
.PHONY: module-tests
module-tests:
	@echo "module-tests: refused: faulty modules are signed only with the test key of a build without PKG_PUBKEY and KMOD_KEY"; false
endif
endif
