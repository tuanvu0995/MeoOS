#!/usr/bin/env python3
"""Test of what the Intel HDA driver does around a start and a stop of the machine (docs/system/audio-design.md,
"Intel HDA"), on the PC in QEMU.

usage: tools/hda-stop-test.py BUILD        (BUILD is a PC image made with `make SOC=qemu-pc AUDIO=1 BUILD=<dir>`)

 - no DMA remapping table: iommu_translation() answers "off" and the driver starts
 - a fresh system plays at volume 30; a saved volume is kept over a restart
 - a power-off while a sound plays: the stop hook turns the stream, CORB and RIRB off and leaves the controller
   in reset. Read from QEMU's trace of the controller's registers (-device ich9-intel-hda,debug=2).

No sound reaches this computer (-audiodev none)."""
import os
import re
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
os.environ["ARCH"] = "amd64"
from c3test.vm import Vm, load_arch  # noqa: E402

failed = []


def check(name, ok, detail=""):
    print(("ok   " if ok else "FAIL ") + name + ("" if ok or not detail else f"\n     {detail}"), flush=True)
    if not ok:
        failed.append(name)


def writes(text):
    """[(register, value)] of the guest's writes in QEMU's trace."""
    return [(m.group(1).strip(), int(m.group(2), 16))
            for m in re.finditer(r"write ([A-Z0-9 _.]+?)\s*:\s*(0x[0-9a-f]+|[0-9a-f]+)", text)]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    build = Path(sys.argv[1])
    out = build / "hda-stop-test"
    out.mkdir(parents=True, exist_ok=True)
    log = out / "hda-qemu.log"
    log.unlink(missing_ok=True)
    vm = Vm(str(out), kernel=str(build / load_arch().KERNEL), name="hda")
    vm.extra_args = ["-audiodev", "none,id=a0", "-device", "ich9-intel-hda,debug=2", "-device", "hda-duplex,audiodev=a0"]
    try:
        vm.boot(fresh_disk=True, timeout=240)
        boot = vm.since(0)
        check("no DMAR table: the answer is off and the driver starts",
              "[vtd] no DMAR table" in boot and "[audio] intel-hda" in boot and "is left alone" not in boot, boot[-2000:])
        t = vm.out("volume")
        check("nothing saved: the volume is 30", "volume 30" in t, t)
        t = vm.out("cat /proc/audio")
        check("... and the mixer uses it", re.search(r"^gain left 2949 ", t, re.M) is not None, t)
        vm.out("volume 50")
        vm.reboot(timeout=240)
        t = vm.out("volume")
        check("a saved volume is kept over a restart", "volume 50" in t, t)

        vm.sh("play -t 440 60000 &")
        time.sleep(2)
        t = vm.out("cat /proc/audio")
        check("a sound is playing", "running 1" in t, t)
        mark = log.stat().st_size
        vm.send("poweroff\r")
        vm.wait_off(60)
        time.sleep(1)
        with open(log, "rb") as f:
            f.seek(mark)
            done = writes(f.read().decode(errors="replace"))
        gctl = [i for i, (reg, _) in enumerate(done) if reg == "GCTL"]
        check("power-off: the controller's reset bit is cleared", bool(gctl) and not done[gctl[-1]][1] & 1,
              str(done[-12:]))
        if gctl:
            before, after = done[:gctl[-1]], done[gctl[-1] + 1:]
            for reg in ("CORBCTL", "RIRBCTL", "OUT4 CTL", "INTCTL"):        # OUT4: the first output stream
                values = [v for r, v in before if r == reg]
                check(f"... after {reg} was turned off", bool(values) and not values[-1] & (0x80000000 if reg == "INTCTL" else 2),
                      str(before[-20:]))
            check("... and nothing is written to the controller afterwards", not after, str(after))
    except Exception as e:  # noqa: BLE001
        check("the run", False, str(e)[-2000:])
    finally:
        vm.cleanup()
    if not failed:
        log.unlink(missing_ok=True)                 # large: kept only when it says why something failed
    print(f"\n{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
