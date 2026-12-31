# Cortex-A53/A57 class cores, no FP/SIMD in the kernel (so no FP state in the task context)
# +nocrc: the CRC32 instructions are optional in ARMv8.0, and the compiler emits them by itself where it may.
# senfs picks them at run time (senfs/src/crc32c.c).
ARCH_CFLAGS := -mcpu=cortex-a53+nocrc -mgeneral-regs-only -mno-outline-atomics -fno-pic -fno-pie
ARCH_LDFLAGS := -Wl,-z,max-page-size=4096 -static
ARCH_LIBS := -lgcc
RUST_TARGET := aarch64-unknown-none-softfloat
# User programs (user/user.mk): C flags, linker flags and extra rustc flags of this architecture
USER_ARCH_CFLAGS  := -mcpu=cortex-a53+nocrc -mgeneral-regs-only -mno-outline-atomics -fno-pic -fno-pie
USER_ARCH_LDFLAGS := -Wl,-z,max-page-size=4096 -Wl,--defsym=C3_USER_BASE=0x100000000
USER_RUSTFLAGS    := -C link-arg=-zmax-page-size=4096 -C relocation-model=static -C link-arg=--defsym=C3_USER_BASE=0x100000000
# The Rust target of the programs that use the FP/SIMD registers (user/user.mk, CRATE_APPS)
USER_HF_RUST_TARGET := aarch64-unknown-none
# for C code of those programs' libraries (ring); Rust for this target requires aligned accesses, so does its C
USER_HF_CFLAGS      := -mcpu=cortex-a53+nocrc -mstrict-align -mno-outline-atomics -fno-pic -fno-pie
# The Rust target of the one program built with std (user/user.mk, the PDF render helper)
USER_STD_RUST_TARGET := aarch64-unknown-linux-musl
