//! On MeoOS Monocypher is part of the C library for apps (user/user.mk), so there is nothing to do. On a host
//! (cargo test) compile sdk/third_party/monocypher with the host C compiler; no crates are needed.
use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("none") {
        return;
    }
    let root = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let src = root.join("../../sdk/third_party/monocypher/monocypher.c");
    println!("cargo:rerun-if-changed={}", src.display());
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let obj = out.join("monocypher.o");
    let lib = out.join("libmonocypher.a");
    let cc = env::var("CC").unwrap_or_else(|_| "cc".into());
    let ok = Command::new(&cc).args(["-O2", "-c"]).arg(&src).arg("-o").arg(&obj).status().map(|s| s.success()).unwrap_or(false);
    assert!(ok, "could not compile Monocypher with {}", cc);
    let _ = std::fs::remove_file(&lib);
    let ok = Command::new("ar").arg("rcs").arg(&lib).arg(&obj).status().map(|s| s.success()).unwrap_or(false);
    assert!(ok, "could not archive Monocypher");
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=monocypher");
}
