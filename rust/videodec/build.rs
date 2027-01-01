//! Compiles the decoders (third_party/dav1d, third_party/libvpx) and src/glue.c into one static library.
//!
//! The compiler is `cc` for the host and `<arch>-elf-gcc` for MeoOS, or whatever `VIDEODEC_CC` names for a target
//! that is not the host. x86-64 gets the C code of both libraries (their assembly there needs nasm and is not
//! vendored). ARM64 gets the NEON code of both libraries, also in soft-float programs: no function takes or
//! returns a floating-point number, and the kernel saves these registers for every process.
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::Mutex;
use std::{env, fs, thread};

const FLAGS: [&str; 8] = [
    "-O2",
    "-std=gnu11",
    "-w",
    "-DNDEBUG",
    "-fomit-frame-pointer",
    "-ffunction-sections",
    "-fdata-sections",
    // damaged VP9 data makes the inverse transforms overflow: let the numbers wrap instead of leaving it open
    "-fwrapv",
];

struct Job {
    source: PathBuf,
    object: String,
    flags: Vec<String>,
}

fn run(cmd: &mut Command) -> Vec<u8> {
    let out = cmd.output().unwrap_or_else(|e| panic!("{cmd:?}: {e}"));
    assert!(out.status.success(), "{cmd:?} failed:\n{}", String::from_utf8_lossy(&out.stderr));
    out.stdout
}

/// Every file below `dir` with this extension, in a fixed order.
fn files(dir: &Path, extension: &str, found: &mut Vec<PathBuf>) {
    let mut entries: Vec<PathBuf> = fs::read_dir(dir).unwrap().map(|e| e.unwrap().path()).collect();
    entries.sort();
    for path in entries {
        if path.is_dir() {
            files(&path, extension, found);
        } else if path.extension().is_some_and(|e| e == extension) {
            found.push(path);
        }
    }
}

fn include(dirs: &[PathBuf]) -> Vec<String> {
    dirs.iter().map(|d| format!("-I{}", d.display())).collect()
}

fn dav1d(root: &Path, arm: bool, jobs: &mut Vec<Job>) {
    let flags = include(&[root.join("config"), root.into(), root.join("include"), root.join("include/dav1d")]);
    let mut sources = Vec::new();
    files(&root.join("src"), "c", &mut sources);
    if arm {
        files(&root.join("src/arm/64"), "S", &mut sources);
    }
    for source in sources {
        let name = source.file_name().unwrap().to_str().unwrap().to_string();
        let in_arm = source.parent().unwrap().ends_with("arm");
        if name.ends_with("_tmpl.S") || (in_arm && !arm) {
            continue; // included by other files, or for another machine
        }
        let depths: &[&str] = if name.ends_with("_tmpl.c") { &["8", "16"] } else { &[""] };
        for depth in depths {
            let mut flags = flags.clone();
            if !depth.is_empty() {
                flags.push(format!("-DBITDEPTH={depth}"));
            }
            let object = format!("dav1d_{}{name}{depth}.o", if in_arm { "arm_" } else { "" });
            jobs.push(Job { source: source.clone(), object, flags });
        }
    }
}

fn libvpx(root: &Path, arm: bool, jobs: &mut Vec<Job>) {
    let config = root.join("config").join(if arm { "neon" } else { "c" });
    let flags = include(&[config.clone(), root.into()]);
    let mut sources = vec![config.join("vpx_config.c")];
    for dir in ["vp8", "vp9", "vpx", "vpx_dsp", "vpx_mem", "vpx_ports", "vpx_scale", "vpx_util"] {
        files(&root.join(dir), "c", &mut sources);
    }
    for source in sources {
        let name = source.strip_prefix(root).unwrap().to_str().unwrap().replace('/', "_");
        // the encoder is rust/videoenc's
        let encoder = name.starts_with("vp8_encoder_") || ["vp8_vp8_cx_iface.c", "vpx_dsp_psnr.c"].contains(&name.as_str());
        if !encoder && (arm || !(name.contains("_arm_") || name.contains("aarch64"))) {
            jobs.push(Job { source, object: format!("{name}.o"), flags: flags.clone() });
        }
    }
}

fn main() {
    let here = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let third_party = here.join("../../third_party");
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let target = env::var("TARGET").unwrap();
    let arm = target.starts_with("aarch64");
    println!("cargo:rerun-if-env-changed=VIDEODEC_CC");
    for path in ["build.rs", "src/glue.c", "src/setjmp.S", "src/setjmp_x86_64.S", "freestanding", "../../sdk/include/c3thread.h"] {
        println!("cargo:rerun-if-changed={path}");
    }

    let mut jobs = Vec::new();
    for (name, add) in [("dav1d", dav1d as fn(&Path, bool, &mut Vec<Job>)), ("libvpx", libvpx)] {
        let root = third_party.join(name);
        println!("cargo:rerun-if-changed={}", root.display());
        add(&root, arm, &mut jobs);
    }
    let flags = include(&[third_party.join("dav1d/include"), third_party.join("libvpx")]);
    jobs.push(Job { source: here.join("src/glue.c"), object: "glue.o".into(), flags });

    let mut cc = "cc".to_string();
    let mut common: Vec<String> = FLAGS.map(String::from).to_vec();
    if target != env::var("HOST").unwrap() {
        let x86 = target.starts_with("x86_64");
        assert!(arm || x86, "videodec: no decoder build for {target} yet, only for ARM64, x86-64 and tests on the host");
        let default = if arm { "aarch64-elf-gcc" } else { "x86_64-elf-gcc" };
        cc = env::var("VIDEODEC_CC").unwrap_or_else(|_| default.to_string());
        common.extend(["-ffreestanding", "-fno-pic"].map(String::from));
        if arm {
            common.extend(["-mcpu=cortex-a53", "-mno-outline-atomics"].map(String::from));
        } else {
            common.extend(["-march=x86-64", "-fno-stack-protector", "-fcf-protection=none"].map(String::from));
        }
        // MeoOS programs have no C library of the target's: ARM64 builds for a bare-metal target, x86-64 compiles
        // with the Linux musl one for want of a bare-metal target with the vector registers (arch.mk)
        if target.contains("-none") || (x86 && target.ends_with("-musl")) {
            let compiler = String::from_utf8(run(Command::new(&cc).arg("-print-file-name=include"))).unwrap();
            common.extend(["-nostdinc".into(), "-isystem".into(), compiler.trim().into()]);
            common.push(format!("-I{}", here.join("freestanding").display()));
            common.push("-U__linux__".into()); // so that a Linux cross compiler serves as well
            let setjmp = if arm { "src/setjmp.S" } else { "src/setjmp_x86_64.S" };
            jobs.push(Job { source: here.join(setjmp), object: "setjmp.o".into(), flags: Vec::new() });
        }
    }

    let objects: Vec<PathBuf> = jobs.iter().map(|j| out.join(&j.object)).collect();
    let queue = Mutex::new(jobs);
    let workers: usize = env::var("NUM_JOBS").ok().and_then(|n| n.parse().ok()).unwrap_or(1);
    thread::scope(|scope| {
        for _ in 0..workers {
            scope.spawn(|| loop {
                let Some(job) = queue.lock().unwrap().pop() else { break };
                let mut cmd = Command::new(&cc);
                cmd.args(&common).args(&job.flags);
                run(cmd.arg("-c").arg(&job.source).arg("-o").arg(out.join(&job.object)));
            });
        }
    });

    let ar = match cc.strip_suffix("gcc") {
        Some(prefix) => format!("{prefix}ar"),
        None => "ar".to_string(),
    };
    let lib = out.join("libsenvideo.a");
    let _ = fs::remove_file(&lib);
    run(Command::new(ar).arg("rcs").arg(&lib).args(&objects));
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=senvideo");
}
