# User space: the SSH library as a static archive for programs that run as processes (the SSH client, the SDK
# agent, a packaged sshd). See docs/network/ssh-client-design.md. Included by the top-level Makefile after user/user.mk,
# whose USER_CFLAGS and object rule it uses.
#
#   lib/ssh/*.c, sdk/lib/sha256.c, Monocypher, user/ssh/ssh_port.c   -> $(BUILD)/user/libssh.a
#
# A C program links it before libc3.a (it uses the C library's string functions, clock and system calls) and
# includes sdk/include/ssh.h. The Rust programs get it on their link line here, also before libc3.a; what a program
# does not use is dropped by the linker. The same sources are built into the kernel image by the top-level
# Makefile, for the kernel's SSH server.
USER_SSH_SRCS := $(wildcard lib/ssh/*.c) sdk/lib/sha256.c sdk/third_party/monocypher/monocypher.c \
                 sdk/third_party/monocypher/monocypher-ed25519.c user/ssh/ssh_port.c
USER_SSH_OBJS := $(patsubst %,$(BUILD)/user/%.o,$(USER_SSH_SRCS))
USER_SSH_LIB  := $(BUILD)/user/libssh.a

$(USER_SSH_OBJS): USER_CFLAGS += -Isdk/third_party/monocypher
# third-party code is built without warnings, as in the kernel image (TP_FLAGS)
$(BUILD)/user/third_party/%.o: USER_CFLAGS += -w

$(USER_SSH_LIB): $(USER_SSH_OBJS)
	@rm -f $@
	$(CROSS)ar rcs $@ $^

-include $(USER_SSH_OBJS:.o=.d)

# the Rust programs (user/user.mk): the archive on the link line in front of libc3.a, and built before them
RUST_LINK := -C link-arg=-L$(abspath $(BUILD)/user) -C link-arg=-lssh $(RUST_LINK)
$(BUILD)/rust.stamp $(patsubst %,$(BUILD)/rust-%.stamp,$(CRATE_APPS)): $(USER_SSH_LIB)
# app packages are linked the same way (tools/c3pkg/c3pkg.mk)
pkg pkg-test-samples: $(USER_SSH_LIB)
