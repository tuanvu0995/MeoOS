# Host build of the SSH library (lib/ssh/) with a test client and a test server. Nothing here is part of
# the OS image: it exists to test the library against stock OpenSSH on the development computer.
#   make -C tools/ssh-host          build into tools/ssh-host/build/
#   python3 tools/ssh-host/run.py   build and run the tests (needs OpenSSH: sshd, ssh, ssh-keygen)
ROOT  := ../..
BUILD ?= build
CC    ?= cc
# The OS's include/ is searched after the computer's own headers (-idirafter): it has headers with system names
# (include/poll.h) that must not replace them here. $(1) is the way back to this directory.
INC    = -I$(1)include -idirafter $(1)$(ROOT)/include -I$(1)$(ROOT)/sdk/third_party/monocypher
CFLAGS := -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer \
          $(call INC,)
LIB   := $(wildcard $(ROOT)/lib/ssh/*.c) $(ROOT)/sdk/lib/sha256.c \
         $(ROOT)/sdk/third_party/monocypher/monocypher.c $(ROOT)/sdk/third_party/monocypher/monocypher-ed25519.c port.c

all: $(BUILD)/client $(BUILD)/server $(BUILD)/rclient
$(BUILD)/%: %.c $(LIB) $(ROOT)/sdk/include/ssh.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $< $(LIB) -o $@
# The Rust client (sdk/rust/meokit/src/ssh.rs, rust/c3apps/src/apps/ssh.rs) on a host stand-in for the system: one rustc run, no
# cargo, no dependencies. The library is built once more without the sanitizers, as a plain archive.
RUSTC ?= rustc
PLAIN := -O1 -g -Wall -Wextra -Wno-unused-parameter
RUST_SRC := rust/main.rs $(ROOT)/sdk/rust/meokit/src/ssh.rs $(ROOT)/rust/c3apps/src/apps/ssh.rs
$(BUILD)/libssh_host.a: $(LIB) layout.c $(ROOT)/sdk/include/ssh.h
	@mkdir -p $(BUILD)/obj
	cd $(BUILD)/obj && $(CC) $(PLAIN) $(call INC,../../) -c $(patsubst %,../../%,$(LIB) layout.c)
	rm -f $@ && ar rcs $@ $(BUILD)/obj/*.o
$(BUILD)/rclient: $(RUST_SRC) $(BUILD)/libssh_host.a
	$(RUSTC) --edition 2021 -O rust/main.rs -L $(BUILD) -l static=ssh_host -o $@
clean:
	rm -rf $(BUILD)
.PHONY: all clean
