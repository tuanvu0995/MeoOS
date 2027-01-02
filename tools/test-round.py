#!/usr/bin/env python3
"""One test round: build the test image once, run every test on it (docs/development/testing.md, "A test round").

    tools/test-round.py [build dir]            ARM64 (default build dir: build-test)
    tools/test-round.py --pc [build dir]       the emulated PC (default: build-test-amd64), only when a PC
                                               kernel or image is made for a real machine
    options: --all         also run the steps whose area did not change
             --since REV   what "changed" is measured against (default: HEAD, the current
                   branch: uncommitted changes; give a branch or commit to count commits too)
             --list        print the steps that would run, and stop

The image is `make TEST_IMAGE=1`: every test switch at once. At most QEMU_LIMIT machines run at the same
time; the tests that measure time run alone. The log of a step that passed is removed; the logs of failed steps
and times.txt stay in <build dir>/test-round/. Exit status 0 only when every step passed."""
import argparse
import fnmatch
import os
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path
import hostsdk  # noqa: F401  (SDKROOT on macOS)

ROOT = Path(__file__).resolve().parent.parent
QEMU_LIMIT = 3
ALONE = QEMU_LIMIT                      # weight of a step that measures time: nothing runs beside it
# the longest case files of the suite, longest first: started early, so that none of them ends the round alone
LONG_CASES = ("14_settings_app", "04_gui", "22_raw_packets", "06_memory", "26_alarm_alerts", "05_apps",
              "14_lifecycle", "30_app_tasks", "21_http_firewall", "16_notifications")


class Step:
    def __init__(self, name, command, areas=None, weight=1, group=None, env=None):
        self.name, self.command, self.weight, self.group = name, command, weight, group
        self.areas = areas              # None: every round. Else paths (fnmatch) that make the step necessary
        self.env = env or {}


def tool(name, *arguments):
    return [sys.executable, "tools/" + name, *arguments]


def suite(build, arch=None):
    """One step per case file: every file boots a machine of its own."""
    stems = sorted(p.stem for p in (ROOT / "tests/cases").glob("*.py"))
    stems.sort(key=lambda s: LONG_CASES.index(s) if s in LONG_CASES else len(LONG_CASES))
    env = {"BUILD": build, "C3_SKIP_BUILD": "1", "C3_SKIP_FRESH": "1"}
    if arch:
        env["ARCH"] = arch
    return [Step("suite-" + s, ["tests/run.sh", s],
                 env=dict(env, C3_OUT="%s/test-round/suite-%s" % (build, s))) for s in stems]


def arm64_steps(build):
    program = lambda name, script, **options: Step(name, tool(script, build), **options)
    make = lambda name, *arguments, **options: Step(name, ["make", *arguments], **options)
    updates = ("soc/qemu-virt/boot/*", "soc/qemu-virt/update*", "kernel/update.c", "proc/sysupdate.c",
               "lib/ab.c", "include/ab.h", "include/update.h", "tools/c3update*", "tools/update*")
    packages = ("kernel/pkg*", "tools/c3pkg*", "tools/sysapp*", "rust/c3apps/updatable.conf", "include/sysapp.h",
                "sdk/include/pkg.h")
    cards = ("drivers/e1000e*", "net/*", "tools/e1000e-test.py")
    return [
        program("proc", "proc-test.py", weight=ALONE),
        program("audio", "audio-qemu-test.py", weight=ALONE),
        program("audio-stall", "audio-stall-test.py", weight=ALONE),

        program("sandbox", "sandbox-qemu-test.py", group="senfs-host"),
        program("net", "net-test.py", env={"NET_TEST_PORT": "52200"}),
        program("ssh", "ssh-test.py", env={"NET_TEST_PORT": "52210"}),
        program("svc", "svc-test.py"),
        program("https", "https-test.py"),
        program("inject", "inject-test.py"),
        program("dnd", "dnd-test.py"),
        program("window-limit", "window-limit-test.py", env={"C3_MEM": "512M"}),
        program("window-switcher", "window-switcher-test.py"),
        program("usb", "usb-test.py"),
        make("abi", "abi-check"),
        make("host", "-C", "tests/host", "OUT=%s" % (ROOT / build / "host-tests")),
        make("senfs", "senfs-test"),
        make("pkg-host", "pkg-test", "BUILD=%s" % (ROOT / build / "host-pkg")),
        Step("appreuse", tool("appreuse-test.py")),
        Step("sysapp-host", tool("sysapp-test.py")),

        program("map-write", "map-write-test.py",
                areas=("fs/*", "proc/page*", "proc/mm*", "tools/map-write-test.py")),
        program("helpers", "helpers-qemu-test.py", group="senfs-host",
                areas=("*helper*",)),
        program("restrict", "restrict-qemu-test.py",
                areas=("*restrict*", "kernel/sandbox*", "proc/syscall.c", "gui/compositor.c")),
        program("tcp-window", "tcp-window-test.py", weight=2,
                areas=("net/*", "tools/tcp-window-test.py")),
        program("e1000e", "e1000e-test.py", areas=cards, env={"E1000E_TEST_PORT": "52410"}),
        Step("e1000e-delay", tool("e1000e-test.py", "--delay", "15", build), areas=cards,
             env={"E1000E_TEST_PORT": "52420"}),
        program("ssh-term", "ssh-term-test.py",
                areas=("lib/ssh/*", "net/ssh*", "*terminal*", "kernel/pty*", "tools/ssh-term-test.py")),
        program("sysapp-qemu", "c3pkg/sysapp_qemu_test.py", group="pkgtest", areas=packages),
        program("sysapp-split", "sysapp-qemu-test.py", group="pkgtest", areas=packages),
        program("repo-qemu", "c3pkg/repo_qemu_test.py", group="pkgtest", areas=packages),
        # these build images of their own (other version numbers, one that cannot boot), in other folders
        Step("update-image", tool("c3update-test.py"), areas=updates),
        Step("disk-grow", tool("disk-grow-test.py", "senfs/build/senfs"), areas=("senfs*", "tools/disk-grow*", *updates)),
        # their variants are built in a folder of their own: they would rebuild the test image under the other steps
        Step("update", tool("update-test.py", build + "-update"), group="update", areas=updates),
        Step("update-gui", tool("update-gui-test.py", build + "-update"), group="update", areas=updates),
        Step("update-powercut", tool("update-powercut-test.py", build + "-update"), group="update", areas=updates),
    ] + suite(build)


def changed_paths(since):
    """Paths that differ from `since`, uncommitted and new files included; None if git cannot say."""
    paths = []
    for arguments in (["diff", "--name-only", since], ["ls-files", "--others", "--exclude-standard"]):
        done = subprocess.run(["git", "-C", str(ROOT), *arguments], capture_output=True, text=True)
        if done.returncode:
            return None
        paths += done.stdout.split()
    return paths


def needed(step, changed):
    if step.areas is None or changed is None or "tools/test-round.py" in changed:
        return True
    return any(fnmatch.fnmatch(path, area) for area in step.areas for path in changed)


def must(command):
    """A build the steps depend on: the round ends if it fails."""
    print("== " + " ".join(command), flush=True)
    if subprocess.run(command, cwd=ROOT).returncode:
        sys.exit("test-round: FAILED: " + " ".join(command))


def prepare_pc(build, jobs):
    """Builds of a PC round: the test image, and the images that start as a PC does (no test switches)."""
    key = ROOT / build / "pc-test-key"
    if not key.exists():
        key.parent.mkdir(parents=True, exist_ok=True)
        must(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)])
    pc, first, second = build + "-pc", build + "-kexec", build + "-kexec2"
    make = ["make", "SOC=qemu-pc", "-j" + jobs, "SSH_KEY=%s.pub" % key]
    must(["make", "SOC=qemu-pc", "-j" + jobs, "BUILD=" + build, "TEST_IMAGE=1"])
    must(make + ["BUILD=" + pc, "pc-image"])
    must(make + ["BUILD=" + pc, pc + "/system.upd"])
    must(make + ["BUILD=" + first, "KEXEC=1", "pc-image"])
    must(make + ["BUILD=" + second, "KEXEC=1"])
    arch, login = {"ARCH": "amd64"}, {"SSH_KEY": str(key)}
    return [
        Step("proc", tool("proc-test.py", build), weight=ALONE, env=arch),
        Step("usb", tool("usb-test.py", "--amd64", build)),
        Step("sandbox", tool("sandbox-qemu-test.py", build), env=arch, group="senfs-host"),
        Step("restrict", tool("restrict-qemu-test.py", build), env=arch),
        Step("pc-boot", tool("pc-boot-test.py", pc), env=login, group="pc-ssh"),
        Step("installed-boot", tool("installed-boot-test.py", pc)),
        Step("kexec", tool("kexec-test.py", first, second + "/c3os.bin"), env=login, group="pc-ssh"),
    ] + suite(build, "amd64")


def run_steps(steps, logs, environment):
    """Run the steps, at most QEMU_LIMIT by weight at once and one of a group at a time. Returns the failed."""
    waiting, failed, times = list(steps), [], []
    free, busy = [QEMU_LIMIT], set()
    changed = threading.Condition()

    def run(step):
        log = logs / (step.name + ".log")
        started = time.time()
        with open(log, "w") as out:
            status = subprocess.run(step.command, cwd=ROOT, env=dict(environment, **step.env),
                                    stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT).returncode
        seconds = time.time() - started
        with changed:
            times.append((seconds, step.name, status))
            if status:
                failed.append(step.name)
                print("FAIL %-32s %5.0f s  exit %d, log %s" % (step.name, seconds, status, log), flush=True)
            else:
                log.unlink()
                print("ok   %-32s %5.0f s" % (step.name, seconds), flush=True)
            free[0] += step.weight
            busy.discard(step.group)
            changed.notify()

    threads = []
    with changed:
        while waiting:
            # a step that needs the whole machine is at the front of the list and is never passed by
            fits = lambda s: s.weight <= free[0] and (s.group is None or s.group not in busy)
            head = waiting[0]
            step = (head if fits(head) else None) if head.weight == ALONE else next(filter(fits, waiting), None)
            if not step:
                changed.wait()
                continue
            waiting.remove(step)
            free[0] -= step.weight
            if step.group:
                busy.add(step.group)
            threads.append(threading.Thread(target=run, args=(step,)))
            threads[-1].start()
    for thread in threads:
        thread.join()
    with open(logs / "times.txt", "w") as out:
        out.writelines("%6.0f  %s%s\n" % (s, n, "  FAILED" if c else "") for s, n, c in sorted(times, reverse=True))
    return failed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", nargs="?")
    parser.add_argument("--pc", action="store_true")
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--since", default="HEAD")   # the current branch
    parser.add_argument("--list", action="store_true")
    args = parser.parse_args()
    build = (args.build or ("build-test-amd64" if args.pc else "build-test")).rstrip("/")
    jobs = os.environ.get("JOBS", str(os.cpu_count() or 4))

    if not args.pc:
        changed = None if args.all else changed_paths(args.since)
        steps = [s for s in arm64_steps(build) if needed(s, changed)]
        skipped = [s.name for s in arm64_steps(build) if not needed(s, changed)]
    if args.list:
        if args.pc:
            sys.exit("--list is for the ARM64 round: the PC round always runs all its steps")
        print("\n".join(s.name for s in steps))
        print("not needed by the changes since %s: %s" % (args.since, ", ".join(skipped) or "none"))
        return 0

    started = time.time()
    environment = dict(os.environ)
    # test runs use four cores (docs/development/testing.md)
    environment.setdefault("QEMU_SMP", "4")
    environment.setdefault("C3_SMP", "4")

    if args.pc:
        steps, skipped = prepare_pc(build, jobs), []
    else:
        must(["make", "-j" + jobs, "BUILD=" + build, "TEST_IMAGE=1"])
        must(["make", "BUILD=" + build, "TEST_IMAGE=1", "pkg", "APP=hello-pkg"])
        environment["C3_TEST_IMAGE"] = build
    # once, before the steps: several of them would otherwise build the senfs tool at the same moment
    must(["make", "-C", "senfs", "tool"])
    built = time.time() - started

    logs = ROOT / build / "test-round"
    shutil.rmtree(logs, ignore_errors=True)
    logs.mkdir(parents=True)
    failed = run_steps(steps, logs, environment)
    if skipped:
        print("not run, their area did not change since %s: %s" % (args.since, ", ".join(skipped)))
    print("test-round: %d steps, %d failed%s; build %.0f s, tests %.0f s"
          % (len(steps), len(failed), ": " + ", ".join(failed) if failed else "", built,
             time.time() - started - built))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
