#!/usr/bin/env python3
"""Cost of the Linux system calls on MeoOS and on Linux, side by side (docs/kernel/syscall-performance.md).

usage: tools/syscall-bench.py [options] [filter ...]

Builds tools/syscall-bench as one static-PIE ARM64 program, builds MeoOS, and runs the program in two virtual
machines of the same shape (QEMU with HVF, same cores, same RAM), one after the other: MeoOS, and an Ubuntu cloud
image as the yardstick. Needs an Apple Silicon Mac, rustup's target aarch64-unknown-linux-musl and, for Linux, an
ARM64 cloud image (--linux-image), which is only read: the run writes to an overlay of its own.

The figures are worth something only on a quiet host: the tool refuses to start when the load average is above
--max-load. Everything it writes goes into <build directory>/syscall-bench/."""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import hostsdk  # noqa: F401  (SDKROOT on macOS)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGET = "aarch64-unknown-linux-musl"
MACHINE = ["-M", "virt,gic-version=3,highmem-ecam=off", "-accel", "hvf", "-cpu", "host"]
RUN_SECONDS = 1200


def arguments():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("filter", nargs="*", help="run only the cases whose name contains one of these")
    a.add_argument("--build", default="build-arm64-bench", help="MeoOS build directory (default: %(default)s)")
    a.add_argument("--jobs", type=int, default=4, help="compile jobs (default: %(default)s)")
    a.add_argument("--cpus", default="1,2", help="core counts to measure (default: %(default)s)")
    a.add_argument("--memory", default="2G", help="RAM of each machine (default: %(default)s)")
    a.add_argument("--quick", action="store_true", help="fewer samples")
    a.add_argument("--only", choices=["meoos", "linux"], help="measure one system")
    a.add_argument("--linux-image", default=os.environ.get("SYSCALL_BENCH_LINUX_IMAGE"),
                   help="ARM64 cloud image in qcow2 format (or SYSCALL_BENCH_LINUX_IMAGE)")
    a.add_argument("--ssh-port", type=int, default=56222, help="host port of the Linux machine (default: %(default)s)")
    a.add_argument("--max-load", type=float, default=3.0, help="highest 1-minute load to start at (default: %(default)s)")
    args = a.parse_args()
    if args.only != "meoos" and not args.linux_image:
        a.error("--linux-image is needed for the yardstick (or --only meoos)")
    return args


def build_program(build):
    """The program as an ordinary static-PIE Linux binary. The flags are those of build_linux_probe() in
    tools/proc-test.py, which explains them."""
    env = dict(os.environ, PATH=os.path.expanduser("~/.cargo/bin") + os.pathsep + os.environ.get("PATH", ""),
               CARGO_TARGET_DIR=os.path.join(build, "syscall-bench", "cargo"))
    have = subprocess.run(["rustc", "--print", "target-libdir", "--target", TARGET], capture_output=True, text=True,
                          env=env, cwd=ROOT)
    if have.returncode or not os.path.isdir(have.stdout.strip()):
        sys.exit(f"syscall-bench: rustc has no {TARGET} target (rustup target add {TARGET})")
    crt = os.path.join(have.stdout.strip(), "self-contained")
    env["RUSTFLAGS"] = " ".join(["-C linker=rust-lld -C relocation-model=pie -C link-self-contained=no",
                                 "-C link-arg=-pie -C link-arg=--no-dynamic-linker"]
                                + [f"-C link-arg={os.path.join(crt, o)}" for o in ("rcrt1.o", "crti.o", "crtn.o")]
                                + [f"-L {crt}"])
    made = subprocess.run(["nice", "cargo", "build", "-j2", "--release", "--target", TARGET, "--manifest-path",
                           os.path.join(ROOT, "tools", "syscall-bench", "Cargo.toml")], env=env)
    if made.returncode:
        sys.exit("syscall-bench: the program did not build")
    return os.path.join(env["CARGO_TARGET_DIR"], TARGET, "release", "syscall-bench")


class Console:
    """A MeoOS machine driven over its serial console."""

    def __init__(self, command):
        self.qemu = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.out = bytearray()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while data := self.qemu.stdout.read1(4096):
            self.out.extend(data)

    def wait(self, text, seconds, start=0):
        end = time.time() + seconds
        while time.time() < end:
            found = self.out[start:].decode(errors="replace")
            if re.search(text, found):
                return found
            time.sleep(0.2)
        sys.exit(f"syscall-bench: MeoOS did not print {text!r}:\n" + self.out.decode(errors="replace")[-2000:])

    def run(self, command, done=r"root@meoos[^\n]*#\s*$", seconds=120):
        start = len(self.out)
        self.qemu.stdin.write((command + "\r").encode())
        self.qemu.stdin.flush()
        return self.wait(done, seconds, start)


def run_c3os(args, build, program, cpus, bench_args):
    with tempfile.NamedTemporaryFile(suffix=".img", dir=os.path.join(build, "syscall-bench")) as disk:
        disk.truncate(256 << 20)
        console = Console(["qemu-system-aarch64", *MACHINE, "-smp", str(cpus), "-m", args.memory,
                           "-kernel", os.path.join(build, "c3os.elf"), "-device", "ramfb",
                           "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                           "-global", "virtio-mmio.force-legacy=false",
                           "-drive", f"file={disk.name},if=none,format=raw,id=hd0",
                           "-device", "virtio-blk-device,drive=hd0", "-device", "virtio-rng-device",
                           "-display", "none", "-serial", "stdio", "-monitor", "none",
                           "-fw_cfg", "name=opt/c3os/syscall-bench,file=" + program])
        try:
            console.wait("login:", 60)
            time.sleep(5)                                   # first-boot work ends
            console.run("root")
            console.run("update fetch syscall-bench /tmp/syscall-bench")
            console.run("chmod 755 /tmp/syscall-bench")
            return console.run("/tmp/syscall-bench " + " ".join(bench_args), r"bench-done cases=\d+", RUN_SECONDS)
        finally:
            console.qemu.kill()
            console.qemu.wait()


def linux_disks(args, work):
    """An overlay of the cloud image and a cloud-init seed with a key made for this run."""
    key, seed = os.path.join(work, "key"), os.path.join(work, "seed")
    for leftover in (key, key + ".pub", seed + ".iso", os.path.join(work, "linux.qcow2")):
        if os.path.exists(leftover):
            os.remove(leftover)
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "bench", "-f", key], check=True)
    os.makedirs(seed, exist_ok=True)
    with open(key + ".pub") as public, open(os.path.join(seed, "user-data"), "w") as data:
        data.write("#cloud-config\nusers:\n  - name: bench\n    shell: /bin/bash\n"
                   f"    ssh_authorized_keys:\n      - {public.read().strip()}\n")
    with open(os.path.join(seed, "meta-data"), "w") as data:
        data.write("instance-id: syscall-bench\nlocal-hostname: bench\n")
    subprocess.run(["hdiutil", "makehybrid", "-quiet", "-iso", "-joliet", "-default-volume-name", "cidata",
                    "-o", seed + ".iso", seed], check=True)
    disk = os.path.join(work, "linux.qcow2")
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "qcow2", "-b",
                    os.path.abspath(args.linux_image), disk], check=True)
    return key, disk, seed + ".iso"


def run_linux(args, work, program, cpus, bench_args):
    key, disk, seed = linux_disks(args, work)
    firmware = os.path.join(os.path.dirname(os.path.dirname(shutil.which("qemu-system-aarch64"))),
                            "share", "qemu", "edk2-aarch64-code.fd")
    ssh_options = ["-i", key, "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                   "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=5"]
    ssh = ["ssh", *ssh_options, "-p", str(args.ssh_port), "bench@127.0.0.1"]
    qemu = subprocess.Popen(["qemu-system-aarch64", *MACHINE, "-smp", str(cpus), "-m", args.memory, "-bios", firmware,
                             "-drive", f"if=virtio,format=qcow2,file={disk}",
                             "-drive", f"if=virtio,format=raw,readonly=on,file={seed}",
                             "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{args.ssh_port}-:22",
                             "-device", "virtio-net-pci,netdev=n0", "-display", "none", "-monitor", "none",
                             "-serial", f"file:{os.path.join(work, 'linux-serial.log')}"])
    try:
        end = time.time() + 300
        while subprocess.run([*ssh, "true"], capture_output=True).returncode:
            if time.time() > end or qemu.poll() is not None:
                sys.exit("syscall-bench: no SSH to the Linux machine, see linux-serial.log")
            time.sleep(3)
        subprocess.run([*ssh, "cloud-init status --wait >/dev/null; sync; sleep 20"], timeout=600)
        subprocess.run(["scp", *ssh_options, "-P", str(args.ssh_port), program, "bench@127.0.0.1:/tmp/syscall-bench"],
                       check=True)
        ran = subprocess.run([*ssh, "uname -r; /tmp/syscall-bench " + " ".join(bench_args)], capture_output=True,
                             text=True, timeout=RUN_SECONDS, check=True)
        return ran.stdout
    finally:
        qemu.kill()
        qemu.wait()


def parse(output):
    """case name -> fields of its line"""
    cases = {}
    for line in output.splitlines():
        if line.startswith("bench case="):
            fields = dict(f.split("=", 1) for f in line.split()[1:])
            cases[fields["case"]] = fields
    return cases


def table(cpus, c3os, linux):
    print(f"\n{cpus} core(s). Ratio: how many times worse MeoOS is than Linux; SLOW above 2.")
    print(f"{'case':34}{'unit':6}{'MeoOS':>12}{'p99':>12}{'Linux':>12}{'p99':>12}{'ratio':>8}")
    for name in dict.fromkeys([*linux, *c3os]):
        a, b = c3os.get(name, {}), linux.get(name, {})
        unit = a.get("unit") or b.get("unit") or "-"

        def show(case, field):
            return case.get(field) or ("unsup." if field == "median" and case.get("status") else "-")

        ratio, verdict = "-", ""
        if "median" in a and "median" in b and float(a["median"]) and float(b["median"]):
            r = float(a["median"]) / float(b["median"])
            r = 1 / r if unit == "MB/s" else r
            ratio, verdict = f"{r:.1f}", "  SLOW" if r > 2 else ""
        print(f"{name:34}{unit:6}{show(a, 'median'):>12}{show(a, 'p99'):>12}{show(b, 'median'):>12}"
              f"{show(b, 'p99'):>12}{ratio:>8}{verdict}")


def main():
    args = arguments()
    load = os.getloadavg()[0]
    if load > args.max_load:
        sys.exit(f"syscall-bench: the load average is {load:.1f}, above {args.max_load}: the figures would mean nothing")
    build = os.path.join(ROOT, args.build)
    work = os.path.join(build, "syscall-bench")
    os.makedirs(work, exist_ok=True)
    program = build_program(build)
    if args.only != "linux":
        made = subprocess.run(["nice", "make", "-C", ROOT, f"-j{args.jobs}", "SOC=qemu-virt", "BUILD=" + args.build])
        if made.returncode:
            sys.exit("syscall-bench: MeoOS did not build")
    bench_args = (["--quick"] if args.quick else []) + args.filter
    if any(not re.fullmatch(r"--quick|\w+", a) for a in bench_args):
        sys.exit("syscall-bench: a filter is part of a case name")
    for cpus in [int(n) for n in args.cpus.split(",")]:
        results = {}
        for system in ["meoos", "linux"]:
            if args.only not in (None, system):
                continue
            before = os.getloadavg()[0]
            print(f"syscall-bench: {system}, {cpus} core(s), host load {before:.1f}", flush=True)
            output = (run_c3os(args, build, program, cpus, bench_args) if system == "meoos"
                      else run_linux(args, work, program, cpus, bench_args))
            with open(os.path.join(work, f"{system}-{cpus}cpu.log"), "w") as log:
                log.write(f"host load before {before:.2f}, after {os.getloadavg()[0]:.2f}\n{output}")
            results[system] = parse(output)
        table(cpus, results.get("meoos", {}), results.get("linux", {}))


if __name__ == "__main__":
    main()
