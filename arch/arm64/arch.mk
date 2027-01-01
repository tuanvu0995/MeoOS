# Cortex-A53/A57 class cores, no FP/SIMD in the kernel (so no FP state in the task context)
# +nocrc: the CRC32 instructions are optional in ARMv8.0, and the compiler emits them by itself where it may.
# senfs picks them at run time (senfs/src/crc32c.c).
ARCH_CFLAGS := -mcpu=cortex-a53+nocrc -mgeneral-regs-only -mno-outline-atomics -fno-pic -fno-pie
ARCH_LDFLAGS := -Wl,-z,max-page-size=4096 -static
ARCH_LIBS := -lgcc
# The targets and flags of programs are the SDK's, so that they have one home
include sdk/arch/arm64/user.mk
# User programs (user/user.mk): C flags, linker flags and extra rustc flags of this architecture
# The Rust target of the programs that use the FP/SIMD registers (user/user.mk, CRATE_APPS)
# for C code of those programs' libraries (ring); Rust for this target requires aligned accesses, so does its C
# The Rust target of the one program built with std (user/user.mk, the PDF render helper)
USER_STD_RUST_TARGET := aarch64-unknown-linux-musl
