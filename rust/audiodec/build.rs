//! Compiles the Opus decoder (third_party/opus, C) into a static library.
//!
//! The compiler is `cc` for the host. For MeoOS it is `aarch64-elf-gcc` or `x86_64-elf-gcc`, or whatever
//! `AUDIODEC_CC` names. No build dependency: the `cc` crate would be one more thing to pin for 64 calls of one
//! command.
use std::env;
use std::path::{Path, PathBuf};
use std::process::Command;

const DIRS: [&str; 3] = ["celt", "silk", "src"];
/// Fixed point: no floating-point library is needed, and it runs in soft-float programs as well.
const FLAGS: [&str; 9] = [
    "-O2",
    "-std=gnu11",
    "-w",
    "-ffunction-sections",
    "-fdata-sections",
    "-DOPUS_BUILD",
    "-DFIXED_POINT",
    "-DDISABLE_FLOAT_API",
    "-DVAR_ARRAYS",
];

fn run(cmd: &mut Command) -> Vec<u8> {
    let out = cmd.output().unwrap_or_else(|e| panic!("{cmd:?}: {e}"));
    assert!(
        out.status.success(),
        "{cmd:?} failed:\n{}",
        String::from_utf8_lossy(&out.stderr)
    );
    out.stdout
}

fn target_flags(target: &str, cc: &str, opus: &Path) -> Vec<String> {
    let include = String::from_utf8(run(Command::new(cc).arg("-print-file-name=include"))).unwrap();
    let mut flags = vec!["-ffreestanding", "-nostdinc", "-fno-pic", "-isystem", include.trim()];
    if target.starts_with("aarch64") {
        flags.extend(["-mcpu=cortex-a53", "-mno-outline-atomics"]);
    }
    if target.ends_with("softfloat") {
        flags.push("-mgeneral-regs-only");
    }
    let mut flags: Vec<String> = flags.into_iter().map(String::from).collect();
    flags.push(format!("-I{}", opus.join("freestanding").display()));
    flags
}

fn main() {
    let opus = Path::new(&env::var("CARGO_MANIFEST_DIR").unwrap()).join("../../third_party/opus");
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let target = env::var("TARGET").unwrap();
    println!("cargo:rerun-if-env-changed=AUDIODEC_CC");
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed={}", opus.display());

    let (cc, extra) = if target == env::var("HOST").unwrap() {
        ("cc".to_string(), Vec::new())
    } else {
        let arch = target.split('-').next().unwrap();
        let cc = env::var("AUDIODEC_CC").unwrap_or_else(|_| format!("{arch}-elf-gcc"));
        let extra = target_flags(&target, &cc, &opus);
        (cc, extra)
    };

    let mut objects = Vec::new();
    for dir in DIRS {
        let mut sources: Vec<PathBuf> = std::fs::read_dir(opus.join(dir))
            .unwrap()
            .map(|e| e.unwrap().path())
            .collect();
        sources.retain(|p| p.extension().is_some_and(|e| e == "c"));
        sources.sort();
        for source in sources {
            let object = out.join(format!("{dir}_{}.o", source.file_stem().unwrap().to_str().unwrap()));
            let mut cmd = Command::new(&cc);
            cmd.args(FLAGS).args(&extra);
            for include in ["include", "celt", "silk"] {
                cmd.arg("-I").arg(opus.join(include));
            }
            run(cmd.arg("-c").arg(&source).arg("-o").arg(&object));
            objects.push(object);
        }
    }

    let ar = match cc.strip_suffix("gcc") {
        Some(prefix) => format!("{prefix}ar"),
        None => "ar".to_string(),
    };
    let lib = out.join("libsenopus.a");
    let _ = std::fs::remove_file(&lib);
    run(Command::new(ar).arg("rcs").arg(&lib).args(&objects));
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=senopus");
}
