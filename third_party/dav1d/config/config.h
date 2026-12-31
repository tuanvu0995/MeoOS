/*
 * What dav1d's meson.build would find out, for the two ways SenOS builds it: ARM64 with NEON assembly, and plain C on
 * every other machine (host tests). Logging and the newer ARM instruction sets are off; how many threads dav1d has is set by
 * its caller.
 */
#pragma once

#ifdef __aarch64__
#define ARCH_AARCH64 1
#define HAVE_ASM 1
#define HAVE_AS_FUNC 0
#else
#define ARCH_AARCH64 0
#define HAVE_ASM 0
#endif
#if defined(__APPLE__)
#define PREFIX 1 /* C names start with an underscore */
#endif

#define ARCH_ARM 0
#define ARCH_X86 0
#define ARCH_X86_32 0
#define ARCH_X86_64 0
#define ARCH_PPC64LE 0
#define ARCH_RISCV 0
#define ARCH_RV32 0
#define ARCH_RV64 0
#define ARCH_LOONGARCH 0
#define ARCH_LOONGARCH32 0
#define ARCH_LOONGARCH64 0
#define ENDIANNESS_BIG 0

#define CONFIG_8BPC 1
#define CONFIG_16BPC 1
#define CONFIG_LOG 0
#define CONFIG_MACOS_KPERF 0
#define TRIM_DSP_FUNCTIONS 0

/* no aligned allocation call is needed: dav1d then aligns inside a larger malloc */
#define HAVE_POSIX_MEMALIGN 0
#define HAVE_MEMALIGN 0
#define HAVE_ALIGNED_ALLOC 0

#define HAVE_DOTPROD 0
#define HAVE_I8MM 0
#define HAVE_SVE 0
#define HAVE_SVE2 0
#define HAVE_AS_ARCH_DIRECTIVE 0
#define HAVE_AS_ARCHEXT_DOTPROD_DIRECTIVE 0
#define HAVE_AS_ARCHEXT_I8MM_DIRECTIVE 0
#define HAVE_AS_ARCHEXT_SVE_DIRECTIVE 0
#define HAVE_AS_ARCHEXT_SVE2_DIRECTIVE 0
