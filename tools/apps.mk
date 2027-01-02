# The app folders (docs/development/app-layout.md): every rust/c3apps/src/bin/<name>/ with a package.conf is an app. Its
# lists are generated into $(BUILD)/gen, so adding a folder is all it takes. Included by the top-level Makefile.
FOLDER_APP_CONFS := $(wildcard rust/c3apps/src/bin/*/package.conf)
FOLDER_APPS      := $(patsubst rust/c3apps/src/bin/%/package.conf,%,$(FOLDER_APP_CONFS))
# A folder with a file named test-only is a test fixture: compiled like any app, in the image and in the lists
# only with TESTS=1. Every folder needs a file named system: what is in the image runs without the sandbox.
FOLDER_TEST_APPS := $(patsubst rust/c3apps/src/bin/%/test-only,%,$(wildcard rust/c3apps/src/bin/*/test-only))
APPS_C           := $(BUILD)/gen/discovered.c

# FORCE: a removed or renamed folder changes the list without any newer file. Unchanged output is not rewritten.
$(BUILD)/gen/apps.stamp: FORCE
	$(PYTHON) tools/genapps.py $(if $(TESTS),--tests) $(addprefix --program ,$(CRATE_APPS) $(PIE_TESTS) lowexec needsinterp) \
	    $(BUILD)/gen $(FOLDER_APP_CONFS)
	@test -f $@ -a ! $(APPS_C) -nt $@ || touch $@
# a command that does nothing, not an empty rule: only after a command does make read the file's time again
$(APPS_C): $(BUILD)/gen/apps.stamp
	@:

$(BUILD)/gen/discovered.c.o: $(APPS_C) gui/discovered.h
	$(CC) $(CFLAGS) -Igui -c $< -o $@
OBJS += $(BUILD)/gen/discovered.c.o
