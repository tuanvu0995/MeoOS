//! TEST PROGRAM, in the image only with `make TESTS=1`, built with the vector registers: does a process keep its FP/SIMD registers while other processes use them?
//!
//! usage: fpprobe <seed> <seconds>
//!
//! Run several at once, more than there are cores, each with its own seed. Each round
//! 1. fills the vector registers (ARM64: q0..q31; x86-64: xmm0..xmm15, or ymm0..ymm15 where the processor has AVX) with a pattern of its seed, spins without a system call (only the timer can take the core
//!    away) and compares every bit;
//! 2. adds in sixteen double accumulators, which stay in registers, and compares with the exact result;
//! 3. checks that the rounding mode (ARM64: FPCR; x86-64: MXCSR), which differs from seed to seed, is still its own.
//!
//! Prints one line at the end: "fpprobe <seed>: ok|FAIL ...".
#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

meokit::app!(probe);

fn probe(args: Vec<String>) {
    let number = |i: usize, or: u64| args.get(i).and_then(|a| a.parse().ok()).unwrap_or(or);
    hard::run(number(1, 1), number(2, 10) as u32);
}

mod cpu {
    #[cfg(target_arch = "aarch64")]
    pub use arm64::{hold, rounding, set_rounding};
    #[cfg(target_arch = "x86_64")]
    pub use x86::{hold, rounding, set_rounding};

    const SPINS: u64 = 3_000_000;

    #[cfg(target_arch = "aarch64")]
    mod arm64 {
        use super::SPINS;
        use core::arch::asm;

        /// Loads 32 vector registers from `from`, spins, stores them to `to`.
        pub fn hold(from: &[u64; 64], to: &mut [u64; 64]) {
            // SAFETY: reads 512 bytes of `from`, writes 512 bytes of `to`; every register it changes is listed
            unsafe {
                asm!(
                    "ldp q0, q1, [{from}, #0]",
                    "ldp q2, q3, [{from}, #32]",
                    "ldp q4, q5, [{from}, #64]",
                    "ldp q6, q7, [{from}, #96]",
                    "ldp q8, q9, [{from}, #128]",
                    "ldp q10, q11, [{from}, #160]",
                    "ldp q12, q13, [{from}, #192]",
                    "ldp q14, q15, [{from}, #224]",
                    "ldp q16, q17, [{from}, #256]",
                    "ldp q18, q19, [{from}, #288]",
                    "ldp q20, q21, [{from}, #320]",
                    "ldp q22, q23, [{from}, #352]",
                    "ldp q24, q25, [{from}, #384]",
                    "ldp q26, q27, [{from}, #416]",
                    "ldp q28, q29, [{from}, #448]",
                    "ldp q30, q31, [{from}, #480]",
                    "2:",
                    "subs {n}, {n}, #1",
                    "b.ne 2b",
                    "stp q0, q1, [{to}, #0]",
                    "stp q2, q3, [{to}, #32]",
                    "stp q4, q5, [{to}, #64]",
                    "stp q6, q7, [{to}, #96]",
                    "stp q8, q9, [{to}, #128]",
                    "stp q10, q11, [{to}, #160]",
                    "stp q12, q13, [{to}, #192]",
                    "stp q14, q15, [{to}, #224]",
                    "stp q16, q17, [{to}, #256]",
                    "stp q18, q19, [{to}, #288]",
                    "stp q20, q21, [{to}, #320]",
                    "stp q22, q23, [{to}, #352]",
                    "stp q24, q25, [{to}, #384]",
                    "stp q26, q27, [{to}, #416]",
                    "stp q28, q29, [{to}, #448]",
                    "stp q30, q31, [{to}, #480]",
                    from = in(reg) from.as_ptr(),
                    to = in(reg) to.as_mut_ptr(),
                    n = inout(reg) SPINS => _,
                    out("v0") _, out("v1") _, out("v2") _, out("v3") _, out("v4") _, out("v5") _, out("v6") _,
                    out("v7") _, out("v8") _, out("v9") _, out("v10") _, out("v11") _, out("v12") _, out("v13") _,
                    out("v14") _, out("v15") _, out("v16") _, out("v17") _, out("v18") _, out("v19") _,
                    out("v20") _, out("v21") _, out("v22") _, out("v23") _, out("v24") _, out("v25") _,
                    out("v26") _, out("v27") _, out("v28") _, out("v29") _, out("v30") _, out("v31") _,
                );
            }
        }

        fn fpcr() -> u64 {
            let v: u64;
            // SAFETY: reads a register of this process
            unsafe { asm!("mrs {v}, fpcr", v = out(reg) v) };
            v
        }

        /// Set the rounding mode that goes with this seed; returns the register's value.
        pub fn set_rounding(seed: u64) -> u64 {
            let mode = (seed % 4) << 22; // FPCR.RMode
            // SAFETY: changes only the rounding mode; the sums of the caller are exact in every mode
            unsafe { asm!("msr fpcr, {v}", v = in(reg) mode) };
            mode
        }

        pub fn rounding() -> u64 {
            fpcr()
        }
    }

    #[cfg(target_arch = "x86_64")]
    mod x86 {
        use super::SPINS;
        use core::arch::asm;

        fn avx() -> bool {
            #[allow(unused_unsafe)] // __cpuid is safe in newer compilers only
            // SAFETY: every x86-64 processor has CPUID
            let ecx = unsafe { core::arch::x86_64::__cpuid(1) }.ecx;
            ecx & (1 << 27) != 0 && ecx & (1 << 28) != 0 // the system saves it, and the processor has AVX
        }

        fn hold_sse(from: &[u64; 64], to: &mut [u64; 64]) {
            // SAFETY: reads and writes 256 bytes of arrays of 512; every register it changes is listed (an
            // xmm name stands for the whole of the wider register)
            unsafe {
                asm!(
                    "movups xmm0, [{from} + 0]",
                    "movups xmm1, [{from} + 16]",
                    "movups xmm2, [{from} + 32]",
                    "movups xmm3, [{from} + 48]",
                    "movups xmm4, [{from} + 64]",
                    "movups xmm5, [{from} + 80]",
                    "movups xmm6, [{from} + 96]",
                    "movups xmm7, [{from} + 112]",
                    "movups xmm8, [{from} + 128]",
                    "movups xmm9, [{from} + 144]",
                    "movups xmm10, [{from} + 160]",
                    "movups xmm11, [{from} + 176]",
                    "movups xmm12, [{from} + 192]",
                    "movups xmm13, [{from} + 208]",
                    "movups xmm14, [{from} + 224]",
                    "movups xmm15, [{from} + 240]",
                    "2:",
                    "dec {n}",
                    "jnz 2b",
                    "movups [{to} + 0], xmm0",
                    "movups [{to} + 16], xmm1",
                    "movups [{to} + 32], xmm2",
                    "movups [{to} + 48], xmm3",
                    "movups [{to} + 64], xmm4",
                    "movups [{to} + 80], xmm5",
                    "movups [{to} + 96], xmm6",
                    "movups [{to} + 112], xmm7",
                    "movups [{to} + 128], xmm8",
                    "movups [{to} + 144], xmm9",
                    "movups [{to} + 160], xmm10",
                    "movups [{to} + 176], xmm11",
                    "movups [{to} + 192], xmm12",
                    "movups [{to} + 208], xmm13",
                    "movups [{to} + 224], xmm14",
                    "movups [{to} + 240], xmm15",
                    from = in(reg) from.as_ptr(),
                    to = in(reg) to.as_mut_ptr(),
                    n = inout(reg) SPINS => _,
                    out("xmm0") _, out("xmm1") _, out("xmm2") _, out("xmm3") _,
                    out("xmm4") _, out("xmm5") _, out("xmm6") _, out("xmm7") _,
                    out("xmm8") _, out("xmm9") _, out("xmm10") _, out("xmm11") _,
                    out("xmm12") _, out("xmm13") _, out("xmm14") _, out("xmm15") _,
                );
            }
        }

        fn hold_avx(from: &[u64; 64], to: &mut [u64; 64]) {
            // SAFETY: reads and writes 512 bytes of arrays of 512; every register it changes is listed (an
            // xmm name stands for the whole of the wider register)
            unsafe {
                asm!(
                    "vmovups ymm0, [{from} + 0]",
                    "vmovups ymm1, [{from} + 32]",
                    "vmovups ymm2, [{from} + 64]",
                    "vmovups ymm3, [{from} + 96]",
                    "vmovups ymm4, [{from} + 128]",
                    "vmovups ymm5, [{from} + 160]",
                    "vmovups ymm6, [{from} + 192]",
                    "vmovups ymm7, [{from} + 224]",
                    "vmovups ymm8, [{from} + 256]",
                    "vmovups ymm9, [{from} + 288]",
                    "vmovups ymm10, [{from} + 320]",
                    "vmovups ymm11, [{from} + 352]",
                    "vmovups ymm12, [{from} + 384]",
                    "vmovups ymm13, [{from} + 416]",
                    "vmovups ymm14, [{from} + 448]",
                    "vmovups ymm15, [{from} + 480]",
                    "2:",
                    "dec {n}",
                    "jnz 2b",
                    "vmovups [{to} + 0], ymm0",
                    "vmovups [{to} + 32], ymm1",
                    "vmovups [{to} + 64], ymm2",
                    "vmovups [{to} + 96], ymm3",
                    "vmovups [{to} + 128], ymm4",
                    "vmovups [{to} + 160], ymm5",
                    "vmovups [{to} + 192], ymm6",
                    "vmovups [{to} + 224], ymm7",
                    "vmovups [{to} + 256], ymm8",
                    "vmovups [{to} + 288], ymm9",
                    "vmovups [{to} + 320], ymm10",
                    "vmovups [{to} + 352], ymm11",
                    "vmovups [{to} + 384], ymm12",
                    "vmovups [{to} + 416], ymm13",
                    "vmovups [{to} + 448], ymm14",
                    "vmovups [{to} + 480], ymm15",
                    from = in(reg) from.as_ptr(),
                    to = in(reg) to.as_mut_ptr(),
                    n = inout(reg) SPINS => _,
                    out("xmm0") _, out("xmm1") _, out("xmm2") _, out("xmm3") _,
                    out("xmm4") _, out("xmm5") _, out("xmm6") _, out("xmm7") _,
                    out("xmm8") _, out("xmm9") _, out("xmm10") _, out("xmm11") _,
                    out("xmm12") _, out("xmm13") _, out("xmm14") _, out("xmm15") _,
                );
            }
        }

        /// Loads the vector registers from `from`, spins, stores them to `to`.
        pub fn hold(from: &[u64; 64], to: &mut [u64; 64]) {
            *to = *from; // without AVX the upper half of the arrays is not used
            to[..if avx() { 64 } else { 32 }].fill(0);
            if avx() {
                hold_avx(from, to)
            } else {
                hold_sse(from, to)
            }
        }

        pub fn rounding() -> u64 {
            let mut v = 0u32;
            // SAFETY: stores the register into v
            unsafe { asm!("stmxcsr [{p}]", p = in(reg) &mut v) };
            u64::from(v & 0x6000) // the rounding bits: the others record what the sums did
        }

        /// Set the rounding mode that goes with this seed; returns the register's rounding bits.
        pub fn set_rounding(seed: u64) -> u64 {
            let v = 0x1f80u32 | ((seed % 4) as u32) << 13;
            // SAFETY: every exception stays masked; the sums of the caller are exact in every mode
            unsafe { asm!("ldmxcsr [{p}]", p = in(reg) &v) };
            u64::from(v & 0x6000)
        }
    }
}

mod hard {
    use super::cpu;
    use meokit::{println, sys};

    const SUMS: u64 = 400_000;

    /// Sixteen running sums of small integers: exact in a double, so any other value is a fault.
    fn sums(seed: u64) -> bool {
        let step: [f64; 16] = core::array::from_fn(|k| (seed * 17 + k as u64) as f64);
        let mut acc = [0.0f64; 16];
        for _ in 0..SUMS {
            for (a, s) in acc.iter_mut().zip(step) {
                *a += s;
            }
        }
        acc.iter().enumerate().all(|(k, &a)| a == ((seed * 17 + k as u64) * SUMS) as f64)
    }

    pub fn run(seed: u64, seconds: u32) {
        let mode = cpu::set_rounding(seed);
        let pattern: [u64; 64] = core::array::from_fn(|i| seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) ^ (i as u64) << 32 ^ i as u64);
        let start = sys::now_ms();
        let (mut rounds, mut bad_registers, mut bad_sums, mut bad_mode) = (0u32, 0u32, 0u32, 0u32);
        while sys::now_ms().wrapping_sub(start) < seconds * 1000 {
            let mut back = [0u64; 64];
            cpu::hold(&pattern, &mut back);
            bad_registers += u32::from(back != pattern);
            bad_sums += u32::from(!sums(seed));
            bad_mode += u32::from(cpu::rounding() != mode);
            rounds += 1;
        }
        let ok = rounds > 0 && bad_registers + bad_sums + bad_mode == 0;
        println!(
            "fpprobe {}: {} {} rounds in {} ms, bad: registers {}, sums {}, rounding mode {}",
            seed, if ok { "ok" } else { "FAIL" }, rounds, sys::now_ms().wrapping_sub(start), bad_registers, bad_sums, bad_mode
        );
    }
}
