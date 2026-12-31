//! Compiles the VP8 encoder of third_party/libvpx and src/glue.c into one static library.
//!
//! The compiler is `cc` for the host and `aarch64-elf-gcc` for MeoOS, or whatever `VIDEODEC_CC` names, as for the
//! decoders (rust/videodec), whose C headers and jump routine are used here too. ARM64 gets the NEON code; the
//! kernel saves those registers for every process.
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::Mutex;
use std::{env, fs, thread};

const FLAGS: [&str; 7] =
    ["-O2", "-std=gnu11", "-w", "-DNDEBUG", "-fomit-frame-pointer", "-ffunction-sections", "-fdata-sections"];

fn run(cmd: &mut Command) -> Vec<u8> {
    let out = cmd.output().unwrap_or_else(|e| panic!("{cmd:?}: {e}"));
    assert!(out.status.success(), "{cmd:?} failed:\n{}", String::from_utf8_lossy(&out.stderr));
    out.stdout
}

/// Every C file below `dir`, in a fixed order.
fn files(dir: &Path, found: &mut Vec<PathBuf>) {
    let mut entries: Vec<PathBuf> = fs::read_dir(dir).unwrap().map(|e| e.unwrap().path()).collect();
    entries.sort();
    for path in entries {
        if path.is_dir() {
            files(&path, found);
        } else if path.extension().is_some_and(|e| e == "c") {
            found.push(path);
        }
    }
}

fn main() {
    let here = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let libvpx = here.join("../../third_party/libvpx");
    let decoder = here.join("../videodec");
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let target = env::var("TARGET").unwrap();
    let arm = target.starts_with("aarch64");
    println!("cargo:rerun-if-env-changed=VIDEODEC_CC");
    for path in ["build.rs", "src/glue.c", "src/math.c", "freestanding"] {
        println!("cargo:rerun-if-changed={path}");
    }
    println!("cargo:rerun-if-changed={}", libvpx.display());

    let config = libvpx.join("config").join(if arm { "neon" } else { "c" });
    let mut sources = vec![config.join("vpx_config.c"), here.join("src/glue.c")];
    for dir in ["vp8", "vpx", "vpx_dsp", "vpx_mem", "vpx_ports", "vpx_scale", "vpx_util"] {
        files(&libvpx.join(dir), &mut sources);
    }
    sources.retain(|s| {
        let name = s.to_string_lossy();
        // the decoder's own files, and on another machine those of ARM
        !(name.ends_with("vp8_dx_iface.c") || name.contains("/vp8/decoder/"))
            && (arm || !(name.contains("/arm/") || name.contains("aarch64")))
    });

    let mut cc = "cc".to_string();
    let mut common: Vec<String> = FLAGS.map(String::from).to_vec();
    common.extend([format!("-I{}", config.display()), format!("-I{}", libvpx.display())]);
    let mut assembly = None;
    if target != env::var("HOST").unwrap() {
        assert!(arm, "videoenc: no encoder build for {target} yet, only for ARM64 and for tests on the host");
        cc = env::var("VIDEODEC_CC").unwrap_or_else(|_| "aarch64-elf-gcc".to_string());
        common.extend(["-ffreestanding", "-fno-pic", "-mcpu=cortex-a53", "-mno-outline-atomics"].map(String::from));
        if target.contains("-none") {
            let compiler = String::from_utf8(run(Command::new(&cc).arg("-print-file-name=include"))).unwrap();
            common.extend(["-nostdinc".into(), "-isystem".into(), compiler.trim().into()]);
            common.push(format!("-I{}", here.join("freestanding").display()));
            common.push(format!("-I{}", decoder.join("freestanding").display()));
            common.push("-U__linux__".into());
            sources.push(here.join("src/math.c"));
            assembly = Some(decoder.join("src/setjmp.S"));
        }
    }
    sources.extend(assembly);

    let objects: Vec<PathBuf> = sources
        .iter()
        .map(|s| out.join(format!("{}.o", s.strip_prefix(&here).or_else(|_| s.strip_prefix(&libvpx)).unwrap_or(s)
            .to_string_lossy().replace(['/', '.'], "_"))))
        .collect();
    let queue = Mutex::new(sources.into_iter().zip(objects.clone()).collect::<Vec<_>>());
    let workers: usize = env::var("NUM_JOBS").ok().and_then(|n| n.parse().ok()).unwrap_or(1);
    thread::scope(|scope| {
        for _ in 0..workers {
            scope.spawn(|| loop {
                let Some((source, object)) = queue.lock().unwrap().pop() else { break };
                run(Command::new(&cc).args(&common).arg("-c").arg(source).arg("-o").arg(object));
            });
        }
    });

    let ar = match cc.strip_suffix("gcc") {
        Some(prefix) => format!("{prefix}ar"),
        None => "ar".to_string(),
    };
    let lib = out.join("libsenvp8enc.a");
    let _ = fs::remove_file(&lib);
    run(Command::new(ar).arg("rcs").arg(&lib).args(&objects));
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=senvp8enc");
}
