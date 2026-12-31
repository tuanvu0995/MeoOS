"""Where things are (the SDK, the OS build, the host tools) and `doctor`, the check of all of them."""
import glob
import os
import re
import shutil
import subprocess
import sys

from . import CRATE, PRODUCT, TOOL
from .errors import EXIT_ENVIRONMENT, MeoError

SDK_DIR = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))      # .../sdk
ROOT = os.path.dirname(SDK_DIR)                                             # the SDK root: the OS source tree
SOC = "qemu-virt"                                   # the one machine the SDK runs apps on today
QEMU = "qemu-system-aarch64"


def _make_var(path, name, default=""):
    """The value of a simple `NAME := value` or `NAME ?= value` line of a make fragment (no make expansion)."""
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                m = re.match(r"%s\s*[:?]?=\s*(.*)$" % re.escape(name), line)
                if m:
                    return m.group(1).split("#")[0].strip()
    except OSError:
        pass
    return default


# What the OS build says about the target: never repeated here, read from its make fragments.
ARCH = _make_var(os.path.join(ROOT, "soc", SOC, "soc.mk"), "ARCH", "arm64")
_ARCH_MK = os.path.join(ROOT, "arch", ARCH, "arch.mk")
RUST_TARGET = _make_var(_ARCH_MK, "RUST_TARGET", "aarch64-unknown-none-softfloat")
USER_RUSTFLAGS = _make_var(_ARCH_MK, "USER_RUSTFLAGS")       # per-architecture flags of user programs
sys.path.append(os.path.join(ROOT, "tools"))
import hostsdk  # noqa: E402,F401  (SDKROOT on macOS, for the programs built for this computer)

CROSS_GCC = _make_var(os.path.join(ROOT, "soc", SOC, "soc.mk"), "CROSS", "aarch64-elf-") + "gcc"
PKG_ARCH = RUST_TARGET.split("-")[0]                # the --arch of the package tool
SCREEN_W, SCREEN_H = 800, 600                       # GUI_W, GUI_H in gui/compositor.c


def build_dir():
    """The OS build directory the tool uses: $MEOAPP_BUILD, or build-sdk in the SDK root."""
    return os.path.abspath(os.environ.get("MEOAPP_BUILD") or os.path.join(ROOT, "build-sdk"))


def cargo():
    """rustup's cargo if there is one: it honours rust-toolchain.toml and has the bare-metal target."""
    own = os.path.expanduser("~/.cargo/bin/cargo")
    return own if os.path.exists(own) else shutil.which("cargo")


def tool_env():
    """The environment for cargo and make: rustup's tools first on PATH, as the OS's Makefile does."""
    env = dict(os.environ)
    env["PATH"] = os.path.expanduser("~/.cargo/bin") + os.pathsep + env.get("PATH", "")
    return env


def need(program, fix):
    path = shutil.which(program)
    if not path:
        raise MeoError("missing-tool", "%s is not installed (not found on PATH)" % program, fix, EXIT_ENVIRONMENT)
    return path


def host_cc_envs():
    """Environments to try for the host C compiler, the current one first. On macOS the SDK that SDKROOT names
    is sometimes unusable (the linker reports "library 'System' not found"), and Apple's python3 sets SDKROOT
    for its children, so every other installed SDK is tried after it."""
    envs = [dict(os.environ)]
    if sys.platform == "darwin":
        current = os.path.realpath(os.environ.get("SDKROOT", "")) if os.environ.get("SDKROOT") else ""
        for sdk in sorted(glob.glob("/Library/Developer/CommandLineTools/SDKs/MacOSX*.sdk"), reverse=True):
            if os.path.realpath(sdk) != current and not os.path.islink(sdk):
                envs.append(dict(os.environ, SDKROOT=sdk))
    return envs


def _run_ok(args):
    try:
        return subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30, env=tool_env())
    except (OSError, subprocess.TimeoutExpired):
        return None


def doctor():
    """Check everything `build` and `run` need. Never raises: each check carries its own fix."""
    checks = []

    def add(name, ok, detail, fix=""):
        checks.append({"name": name, "ok": bool(ok), "detail": detail, "fix": "" if ok else fix})

    add("python", sys.version_info >= (3, 9), "Python %d.%d" % sys.version_info[:2], "install Python 3.9 or newer")
    add("sdk", os.path.isfile(os.path.join(SDK_DIR, CRATE, "Cargo.toml")) and os.path.isfile(os.path.join(ROOT, "user", "app.ld")),
        ROOT, "use the %s command from a complete %s source tree" % (TOOL, PRODUCT))
    gcc = shutil.which(CROSS_GCC)
    add("cross-compiler", gcc, gcc or CROSS_GCC + " not found", "brew install aarch64-elf-gcc")
    make = shutil.which("make")
    add("make", make, make or "make not found", "xcode-select --install")
    c = cargo()
    add("cargo", c, c or "cargo not found", "install rustup from https://rustup.rs, then: rustup target add " + RUST_TARGET)
    if c:
        r = _run_ok(["rustc", "--print", "target-libdir", "--target", RUST_TARGET])
        libdir = r.stdout.decode().strip() if r and r.returncode == 0 else ""
        add("rust-target", libdir and os.path.isdir(libdir), RUST_TARGET, "rustup target add " + RUST_TARGET)
    qemu = shutil.which(QEMU)
    add("qemu", qemu, qemu or QEMU + " not found", "brew install qemu")
    cc = shutil.which("cc")
    add("host-compiler", cc, cc or "cc not found", "xcode-select --install")
    b = build_dir()
    built = os.path.isfile(os.path.join(b, "c3os.elf")) and os.path.isfile(os.path.join(b, "user", "libc3.a"))
    add("os-build", built, b, "%s build   (builds the OS once, a few minutes)" % TOOL)
    ok = all(ch["ok"] for ch in checks if ch["name"] != "os-build")
    return {"ready": ok, "checks": checks, "sdk_root": ROOT, "build_dir": b}
