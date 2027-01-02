# x86-64 baseline. No SSE/x87 in the kernel (so no FP state in the task context) and no red zone: interrupts
# arrive on the stack of the interrupted code. libgcc is not linked: it is built with a red zone.
ARCH_CFLAGS := -m64 -march=x86-64 -mno-red-zone -mgeneral-regs-only -fno-pic -fno-pie -fno-stack-protector \
               -fcf-protection=none -fno-asynchronous-unwind-tables
# noexecstack: no object needs an executable stack (third-party C files carry no .note.GNU-stack marker)
ARCH_LDFLAGS := -Wl,-z,max-page-size=4096 -Wl,-z,noexecstack -static -Wl,--build-id=none
ARCH_LIBS :=
# The targets and flags of programs are the SDK's, so that they have one home
include sdk/arch/x86_64/user.mk
# User programs (user/user.mk): C flags, linker flags and extra rustc flags of this architecture. No FP in C, as
# on ARM64; linked at USER_BASE (arch.h), below 2 GB, where both the small code model of C and the kernel code
# model of Rust's precompiled libraries for this target (sign-extended 32-bit addresses) reach everything.
# Programs that need the vector registers (user.mk, CRATE_APPS) are built for a hard-float Rust target. x86-64 has
# no bare-metal one on stable Rust, so the Linux musl target is used as a way to compile only: they are no_std, start
# at our crt0, link libc3.a and no other library (docs/network/https-design.md). The kernel stays without SSE.
# rust-lld as for the other programs, without the C runtime the target brings; the libc crate asks for -lc, which
# an empty archive answers, so a symbol that libc3.a does not define fails the link.
USER_CRATE_APPS     := music video wget awk software playcheck fpprobe

# The kernel is linked in the top 2 GB of the address space (layout.h)
ARCH_CFLAGS += -mcmodel=kernel
# Code that runs before the kernel's page tables exist, at whatever address the boot loader put the image:
# position independent, and checked to contain no absolute address. The last files are the kernel's own, used by
# the UEFI stage as well: the loader verifies and chooses a system slot
EARLY_OBJS := $(BUILD)/arch/x86_64/early.c.o $(BUILD)/arch/x86_64/efi.c.o $(BUILD)/arch/x86_64/efi_log.c.o \
              $(BUILD)/arch/x86_64/ramrange.c.o $(BUILD)/arch/x86_64/slotload.c.o \
              $(BUILD)/arch/x86_64/gopmode.c.o $(BUILD)/arch/x86_64/bootpath.c.o \
              $(addprefix $(BUILD)/,lib/ab.c.o lib/abboot.c.o sdk/lib/sha256.c.o sdk/lib/string.c.o \
                sdk/third_party/monocypher/monocypher.c.o sdk/third_party/monocypher/monocypher-ed25519.c.o)
$(EARLY_OBJS): CFLAGS += -fpie -mcmodel=small
BIN_CHECK = @$(CROSS)objdump -r $(EARLY_OBJS) > $@.reloc || { rm -f $@ $@.reloc; exit 1; }; \
            if awk '/^RELOCATION RECORDS/ { dbg = /\.debug/ } !dbg' $@.reloc | \
               grep -E 'R_X86_64_(64|32|32S|GOT[A-Z0-9]*)[[:space:]]'; then \
            echo "error: absolute address in early boot code (the files of EARLY_OBJS, arch/x86_64/arch.mk)"; \
            rm -f $@ $@.reloc; exit 1; fi; rm -f $@.reloc
# lowexec (user.mk) is linked below USER_LOW_BASE, to be refused
