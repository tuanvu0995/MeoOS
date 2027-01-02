#!/usr/bin/env python3
"""Power cuts during a system update, on a disk that loses unflushed writes.

    tools/update-powercut-test.py [build dir] [rounds] [seed]      (default: build-arm64 12 1)

tools/update-test.py cuts the power by killing QEMU, but then the host still holds everything the
guest wrote, flushed or not. Here the disk is served by tools/lossydisk.py (the module that
tools/powercut-test.py uses for the file system): a write stays in a volatile cache until the guest
flushes, and at the cut about half of the unflushed writes are thrown away. That is what shows
whether the update code syncs at the right points (docs/system/updates.md, "Durability").

The cut is placed by POSITION in the installation's sequence of writes and flushes, not by time, so
the result does not depend on the speed of the host. The disk watches what the guest sends to the
system area (boot state copies, slot B) and stops serving at a chosen request; nothing after that
request reaches the disk. A first run without a cut measures the sequence of one installation and
checks its order. Then every phase is cut at least once:

    writing-state   the "writing" boot state is durable, the slot is still untouched
    payload         in the middle of the payload, at a write chosen from the seed
    payload-header  the payload is durable, the header is not written yet
    header-pending  the header is durable, the boot state still says "writing"
    state-save      the "pending" boot state is written but not flushed (it may or may not survive)
    after           the installation is complete

and the remaining rounds repeat phases chosen from the seed, among them cuts in front of the other
flushes. After each cut the disk is booted again through the loader. A round passes if the next
boot is one of exactly two things, and the one its phase allows:

    old   slot A, version 0.1.0, nothing pending (the update is lost, the system is not)
    new   slot B on trial, verified by the loader, then confirmed healthy

"after" must give the new system, "state-save" may give either, every earlier phase the old one.
Anything else fails: a pending slot that does not verify, a halted loader, an unreadable boot state,
a file system that is formatted again, a system that does not come up.

Each round prints its phase, how many unflushed writes there were and how many of them were lost,
and old or new; a table per phase follows. A phase whose cut point was never reached is listed as
NOT VERIFIED and fails the run: it is never passed silently. The seed is printed, and with the
same seed the same cut points are chosen (which unflushed writes are lost is drawn from the seed
too). Exit status as tools/update-test.py: 0 all passed, 1 a failure, 2 the run could not be set
up. Uses no network ports."""
import importlib.util, os, random, re, shutil, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
args = sys.argv[1:]
sys.argv = sys.argv[:2]                     # update-test.py reads the build directory from argv[1]
spec = importlib.util.spec_from_file_location("update_test", os.path.join(ROOT, "tools", "update-test.py"))
T = importlib.util.module_from_spec(spec)
spec.loader.exec_module(T)
from lossydisk import Disk

BUILD = T.BUILD
ROUNDS = int(args[1]) if len(args) > 1 else 12
SEED = int(args[2]) if len(args) > 2 else 1
OUT = os.path.join(BUILD, "update-powercut")

# phase -> (the request at which the disk stops, what the next boot may be)
PHASES = {
    "writing-state":  ("header-zero",   "old"),
    "payload":        ("payload",       "old"),
    "payload-header": ("header",        "old"),
    "header-pending": ("state2",        "old"),
    "state-save":     ("state2-flush",  "old or new"),
    "after":          ("after",         "new"),
    # in front of the other flushes: the writes of that step are still in the cache
    "state1-flush":   ("state1-flush",  "old"),
    "payload-flush":  ("payload-flush", "old"),
    "header-flush":   ("header-flush",  "old"),
}
REQUIRED = ["writing-state", "payload", "payload-header", "header-pending", "state-save", "after"]
# One installation, as the disk sees it in the system area: the writes in this order (the payload is
# many writes), and at least one flush between the steps marked with "|". The file system may flush
# at other moments as well; that does no harm.
WRITES = ["state1", "header-zero", "payload", "header", "state2"]
SEQUENCE = "state1 | header-zero, payload ... | header | state2 | (end)"

def in_order(labels):
    """Do the requests of one installation follow SEQUENCE?"""
    writes, flushed, last = [], {}, None
    for l in labels:
        if l.endswith("-flush"):
            flushed[last] = True
        else:
            if l != last: writes.append(l)
            if l in ("header", "state2") and not flushed.get(last): return False    # the step before was not durable yet
            if l == "header-zero" and not flushed.get("state1"): return False
            last = l
    return writes == WRITES and bool(flushed.get("state2"))


class _Stop(EOFError):
    """Raised in the serving thread at the cut: lossydisk's loop ends on EOFError."""


class Installation:
    """A lossydisk.Disk that is watched for where an installation is, and stops at a chosen request.

    lossydisk counts only the writes that are unflushed at the moment (arm(n)); a position in the
    whole sequence needs the total, the flushes and where each write goes. That is collected here
    from the disk's callbacks. The requests of the system area are labelled, and when the request
    named by `target` arrives, disk.cut is set and the request is not carried out: the serving
    thread ends there, so nothing later reaches the disk."""
    def __init__(self, image_path, sock_path, rng, slot_b, slot_size):
        self.slot_b, self.slot_end = slot_b, slot_b + slot_size
        self.watching = False               # set when the installation is started
        self.target, self.payload_at = None, 0
        self.labels = []                    # requests of the installation so far, in order
        self.payload_writes = self.state_writes = self.header_writes = 0
        self.open = None                    # the last system-area write that no flush has followed yet
        self.flushing = None                # the write that the flush being carried out makes durable
        self.finished = False               # the flush after the second state write has been carried out
        self.disk = Disk(image_path, sock_path, rng)        # set up before QEMU connects
        self.disk.on_write = self.on_write
        self.disk.before_flush, self.disk.on_flush = self.before_flush, self.on_flush

    def arrive(self, label, write=False):
        """A labelled request has arrived. Stops here if it is the target."""
        hit = label == self.target and (label != "payload" or self.payload_writes == self.payload_at)
        if hit or (self.target == "after" and self.finished):
            if write: self.disk.pending.pop()       # the write of this request never reaches the disk
            self.disk.cut.set()
            raise _Stop()
        self.labels.append(label)

    def on_write(self, off, n):
        if not self.watching:
            return
        if 0x1000 <= off < 0x3000:          # a boot state copy
            self.state_writes += 1
            self.open = "state%d" % self.state_writes
            self.arrive(self.open, True)
        elif off == self.slot_b:            # the slot's header block: zeroed first, written last
            self.header_writes += 1
            self.open = "header-zero" if self.header_writes == 1 else "header"
            self.arrive(self.open, True)
        elif self.slot_b < off < self.slot_end:
            self.payload_writes += 1
            self.open = "payload"
            self.arrive("payload", True)
        elif self.target == "after" and self.finished:
            self.arrive("data", True)       # the file system's first write after the installation

    def before_flush(self):
        if not self.watching:
            return
        self.flushing, self.open = self.open, None
        if self.flushing:
            self.arrive(self.flushing + "-flush")
        elif self.target == "after" and self.finished:
            self.arrive("data-flush")

    def on_flush(self):
        if self.flushing == "state2": self.finished = True

    def summary(self):
        """The labels with the payload writes counted, e.g. [..., "payload x33", "payload-flush", ...]."""
        out = []
        for l in self.labels:
            if l == "payload" and out and out[-1].startswith("payload x"):
                out[-1] = "payload x%d" % (int(out[-1][9:]) + 1)
            else:
                out.append("payload x1" if l == "payload" else l)
        return out


def nbd(sock):
    return "nbd+unix:///?socket=%s" % sock

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    T.OUT = OUT
    rng = random.Random(SEED)
    replay = "tools/update-powercut-test.py %s %d %d" % (BUILD, ROUNDS, SEED)
    T.log("== seed %d, %d rounds; replay: %s" % (SEED, ROUNDS, replay))
    T.log("== building: version %s (%s) and version %s" % (T.V1, BUILD, T.V2))
    T.make(BUILD, "ab", "VERSION=" + T.V1)
    v2 = T.variant("-v2", "VERSION=" + T.V2)

    # the prepared disk: version 0.1.0 in slot A, the update file on the data partition, all of it flushed
    base = os.path.join(OUT, "base.img")
    T.run(T.C3UPDATE + ["disk", "-o", base, os.path.join(BUILD, "system.upd")])
    q = T.Qemu(base, "prepare", [("good", v2)])
    if not q.login():
        T.abort("version 0.1.0 does not boot from the prepared disk", T.lines(q.buf, "[loader]", "[update]")[-8:])
    q.cmd("mkdir -p /var/upd")
    rc, out = q.cmd("update fetch good /var/upd/good.upd; sync", 300)
    if rc != 0:
        T.abort("copy the update file to the data partition", T.lines(out, "update:"))
    time.sleep(1)
    q.kill()

    import c3update
    layout = c3update.parse_super(open(base, "rb").read(4096))
    slot_b, slot_size = layout["slot_off"][1], layout["slot_size"]
    disk, sock = os.path.join(OUT, "disk.img"), os.path.join(OUT, "nbd.sock")

    def start(name, target=None, payload_at=0):
        """A fresh copy of the prepared disk behind a watched lossy disk, booted and logged in."""
        shutil.copyfile(base, disk)
        lossy = Installation(disk, sock, rng, slot_b, slot_size)
        q = T.Qemu(nbd(sock), name, cache="writeback")      # the guest's flushes decide what is durable
        if not q.login(120):
            T.abort("%s: the system does not boot from the lossy disk" % name, T.lines(q.buf, "[loader]", "[update]", "[blk]")[-8:])
        lossy.target, lossy.payload_at, lossy.watching = target, payload_at, True
        q.pos = len(q.buf)
        q.send("update apply /var/upd/good.upd")
        return lossy, q

    # one complete installation without a cut: what does the disk see, and in which order?
    lossy, q = start("measure")
    done = q.expect(r"\[update\] version 0.2.0 installed in slot B, pending", 300)
    time.sleep(2)
    q.kill()
    lossy.disk.power_cut(1.0)
    seen = lossy.summary()
    npayload = lossy.payload_writes
    T.log("== one installation, as the disk sees it: " + ", ".join(seen))
    if not done or not in_order(lossy.labels) or npayload < 2:
        T.abort("the installation's writes and flushes are not in the expected order (%s)" % SEQUENCE, seen)

    plan = list(REQUIRED) + [rng.choice(sorted(PHASES)) for _ in range(max(0, ROUNDS - len(REQUIRED)))]
    plan = plan[:max(ROUNDS, 0)]
    stats = {p: {"cut": 0, "old": 0, "new": 0, "lost": 0, "failed": 0} for p in PHASES}
    for r, phase in enumerate(plan, 1):
        target, allowed = PHASES[phase]
        at = rng.randint(2, npayload) if target == "payload" else 0
        lossy, q = start("round%d-cut" % r, target, at)
        if target == "after":               # the installation ends, then the first request after it is the cut
            q.expect(r"\[update\] version 0.2.0 installed in slot B, pending", 300)
            reached = lossy.disk.cut.wait(5) or lossy.finished
        else:
            reached = lossy.disk.cut.wait(300)
        reported = "[update] version 0.2.0 installed in slot B, pending" in q.buf
        q.kill()
        unflushed = lossy.disk.power_cut()
        where = phase + (" (payload write %d of %d)" % (at, npayload) if target == "payload" else "")
        if not reached:
            T.case("round %d" % r, "%s: the cut point was never reached" % where, False,
                   ["requests seen: " + ", ".join(lossy.summary())] + T.lines(q.buf, "update:", "[update]")[-4:] + ["replay: " + replay])
            continue
        stats[phase]["cut"] += 1
        stats[phase]["lost"] += lossy.disk.dropped

        q = T.Qemu(disk, "round%d-boot" % r)                # the image as the cut left it
        boot = q.expect(r"\[update\] running system slot (\w), version ([\d.]+)[^\n]*", 120)
        new = bool(boot) and boot.group(1) == "B" and boot.group(2) == "0.2.0" and "ON TRIAL" in boot.group(0)
        old = bool(boot) and boot.group(1) == "A" and boot.group(2) == "0.1.0" and "ON TRIAL" not in boot.group(0)
        conf = q.expect(r"\[update\] slot B \(version 0.2.0\) confirmed healthy", 60) if new else None
        q.pos = 0
        logged = bool(boot) and q.login(120)
        _, st = q.cmd("update status") if logged else (None, "")
        bad = T.lines(q.buf, "ROLLBACK", "REJECTED", "FATAL", "halted", "rebuilding", "formatting")
        q.kill()
        if new:
            ok = bool(conf) and logged and "active B" in st and not bad and "new" in allowed
        else:
            ok = old and logged and not reported and "pending -" in st and "boot state: unreadable" not in st and not bad and "old" in allowed
        result = "new" if new else "old" if old else "NEITHER"
        if result in stats[phase]: stats[phase][result] += 1
        if not ok: stats[phase]["failed"] += 1
        T.case("round %d" % r, "%s: %d unflushed writes, %d lost; next boot: %s system (allowed: %s)" % (
                   where, unflushed, lossy.disk.dropped, result, allowed), ok,
               ["requests carried out before the cut: " + ", ".join(lossy.summary()[-4:]),
                "reported as installed before the cut: %s" % reported]
               + T.lines(q.buf, "[loader] state", "[loader] trying", "[loader] slot", "[loader] booting", "[update] running")[:6]
               + T.lines(st, "boot state:", "slot B") + bad + ([] if ok else ["replay: " + replay]))

    T.log("\n== per phase: cuts, old system, new system, unflushed writes lost, failed rounds")
    missing = []
    for p in REQUIRED + sorted(set(PHASES) - set(REQUIRED)):
        c = stats[p]
        if c["cut"]:
            T.log("   %-15s %2d cuts  %2d old  %2d new  %3d lost  %d failed" % (p, c["cut"], c["old"], c["new"], c["lost"], c["failed"]))
        elif p in REQUIRED:
            missing.append(p)
            T.log("   %-15s NOT VERIFIED: never cut in this run" % p)
        else:
            T.log("   %-15s not chosen in this run (optional)" % p)
    T.case("coverage", "every phase of the installation was cut at least once", not missing,
           ["NOT VERIFIED: " + ", ".join(missing)] if missing else [])
    T.summary()

if __name__ == "__main__":
    main()
    T.abort("the run ended without its summary")
