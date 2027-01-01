#!/usr/bin/env python3
"""Driver lists on the host: what tools/c3repo.py writes and sdk/lib/driver_list.c accepts and refuses.

    driver_list_test.py <the program built from driver_list_test.c>"""
import calendar, datetime, os, random, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import c3repo  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3sign  # noqa: E402

PROG = sys.argv[1]
TOOL = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "c3repo.py")
results = []


def check(ok, what, detail=""):
    results.append(ok)
    if not ok:
        print("FAIL %s\n     %s" % (what, detail))


def module(name, devices, version=1 << 20 | 2 << 10 | 3, interface=b"\xab" * 32, arch=2, text=b"\x90" * 5000):
    """A file of the form tools/kmod.py writes, with nothing in it but the list and a signature of zeros."""
    before = b"rodata.."
    rodata = before + b"".join(c3repo.DEVICE.pack(*d) for d in devices)
    at = (len(text) + 4095) // 4096 * 4096 + len(before)
    head = c3repo.KMOD_HEADER.pack(b"MEOKMOD1", 2, c3repo.KMOD_HEADER.size, arch, 0, len(text), len(rodata), 4, 64, 0,
                                   1, 2, version, interface, name.encode(), at, len(devices))
    return head + text + rodata + b"data" + bytes(48 + 2 * 16 + 64)


CARD = [(1, 3, 0x8086, 0x0d4f, 0, 0, 0, 0), (1, 28, 0, 0, 2, 0, 0, 0)]
OTHER = [(2, 3, 0x0bda, 0x8153, 0, 0, 0, 0), (2, 28, 0, 0, 3, 1, 1, 0), (2, 29, 0x0a5c, 0, 0xe0, 1, 1, 0),
         (3, 2, 0, 25, 0, 0, 0, 0)]

with tempfile.TemporaryDirectory() as d:
    seed, other = os.urandom(32), os.urandom(32)
    pub, pub2 = c3sign.public_key(seed).hex(), c3sign.public_key(other).hex()
    site = os.path.join(d, "site")
    os.makedirs(site)

    def put(name, data):
        open(os.path.join(site, name), "wb").write(data)

    put("card.kmod", module("card", CARD))
    put("card-old.kmod", module("card", CARD[:1], interface=b"\xcd" * 32))
    put("other.kmod", module("other", OTHER))
    day = datetime.date(2028, 2, 29)
    after = calendar.timegm((2028, 3, 1, 0, 0, 0))
    good = c3repo.make_driver_list(site, 5, day, {"card": "A network card", "other": "Other things"})

    def run(data, sig=None, key=pub, nxt="-", serial=0, now=after - 1):
        open(os.path.join(d, "l"), "wb").write(data)
        open(os.path.join(d, "s"), "wb").write(sig or c3repo.sign_driver_list(seed, data))
        r = subprocess.run([PROG, os.path.join(d, "l"), os.path.join(d, "s"), key, nxt, str(serial), str(now)],
                           capture_output=True, text=True)
        if r.returncode:
            return "crash", r.stdout + r.stderr
        return int(r.stdout.split()[1]), r.stdout

    def expect(code, what, *args, **kw):
        got, out = run(*args, **kw)
        check(got == code, what, "wanted %s, got %s\n%s" % (code, got, out))
        return out

    out = expect(0, "a list the tool made is accepted", good)
    size = len(module("card", CARD))
    for want in ("list 5|%d|3\n" % after,
                 "driver card 1.2.3 1050627 2 %d abab card.kmod|A network card\n"
                 "device 1 3 8086:0d4f 00.00.00\ndevice 1 28 0000:0000 02.00.00\n" % size,
                 "cdcd card-old.kmod|A network card\ndevice 1 3 8086:0d4f 00.00.00\ndriver ",
                 "other.kmod|Other things\ndevice 2 3 0bda:8153 00.00.00\ndevice 2 28 0000:0000 03.01.01\n"
                 "device 2 29 0a5c:0000 e0.01.01\ndevice 3 2 0000:0019 00.00.00\n"):
        check(want in out, "its facts, drivers and devices", "wanted %r in\n%s" % (want, out))
    empty = b"".join(good.splitlines(True)[:3])
    expect(0, "a list without a driver", empty)
    expect(0, "signed by the announced next key", good, key=pub2, nxt=pub)
    expect(-2, "signed by another key", good, key=pub2)
    expect(-2, "signed by neither key", good, sig=c3repo.sign_driver_list(os.urandom(32), good), nxt=pub2)
    expect(-2, "changed after signing", good.replace(b"A network", b"B network"), sig=c3repo.sign_driver_list(seed, good))
    expect(-2, "a signature made for an app list", good, sig=c3repo.sign_list(seed, good))
    expect(-4, "an older serial", good, serial=6)
    expect(0, "the same serial", good, serial=5)
    expect(-5, "on the day after it expired", good, now=after)
    expect(-6, "without a date", good, now=0)
    card = good[good.index(b"driver card"):good.index(b"driver other")]
    one = b"device pci 8086:0d4f\n"
    for what, bad in (
            ("empty", b""), ("an app list", good.replace(b"senos-drivers", b"senos-repo")),
            ("another version", good.replace(b"drivers 1", b"drivers 2")), ("no newline at the end", good[:-1]),
            ("an unknown line", good + b"mirror x\n"), ("serial zero", good.replace(b"serial 5", b"serial 0")),
            ("a header out of order", good.replace(b"serial 5\nexpires 2028-02-29\n", b"expires 2028-02-29\nserial 5\n")),
            ("a bad date", good.replace(b"2028-02-29", b"2027-02-29")),
            ("a title before any driver", empty + b"title x\n"), ("a device before any driver", empty + one),
            ("two titles", good.replace(b"title Other things\n", b"title Other things\n" * 2)),
            ("no title", good.replace(b"title Other things\n", b"")),
            ("a driver without devices, last", good[:good.index(b"device usb 0bda")]),
            ("a driver without devices, first", good.replace(b"title A network card\n" + one, b"title x\n", 1)),
            ("65 devices", good + b"device virtio 1\n" * 61), ("65 drivers", good + card * 31),
            ("a path as file name", good.replace(b" card.kmod", b" a/card.kmod")),
            ("another kind of file", good.replace(b" card.kmod", b" card.c3pkg")),
            ("a bad driver name", good.replace(b"driver other", b"driver Other")),
            ("an unknown processor", good.replace(b"x86_64", b"riscv")),
            ("a size over 1 MiB", good.replace(b" %d " % size, b" 1048577 ")),
            ("a short interface", good.replace(b"ab" * 32, b"ab" * 31)),
            ("a title too long", good.replace(b"Other things", b"x" * 48)),
            ("a title outside ASCII", good.replace(b"Other", "Оther".encode())),
            ("upper-case ids", good.replace(b"8086:0d4f", b"8086:0D4F")),
            ("an unknown bus", good.replace(b"device virtio", b"device isa")),
            ("virtio id zero", good.replace(b"virtio 25", b"virtio 0")),
            ("a PCI vendor with a class", good.replace(b"device usb 0a5c", b"device pci 0a5c")),
            ("a word too many", good.replace(b"0bda:8153", b"0bda:8153 x")),
            ("a space at the end", good.replace(b"0bda:8153", b"0bda:8153 "))):
        assert bad != good, what
        expect(-1, "refused: " + what, bad)
    expect(0, "64 devices", good + b"device virtio 1\n" * 60)
    # random damage is refused or accepted, never a crash (the sanitisers are on); signed, so that it is read whole
    rng = random.Random(1)
    crashed = 0
    for _ in range(400):
        b = bytearray(good)
        for _ in range(rng.randint(1, 6)):
            i = rng.randrange(len(b))
            b[i:i + rng.randint(0, 3)] = bytes(rng.randrange(256) for _ in range(rng.randint(0, 3)))
        crashed += run(bytes(b), sig=bytes(64))[0] == "crash"
    check(not crashed, "400 damaged lists without a crash", "%d crashed" % crashed)

    # the tool itself
    keyfile = os.path.join(d, "key")
    open(keyfile, "w").write(seed.hex())

    def tool(*titles):
        cmd = [sys.executable, TOOL, "drivers", site, "--key", keyfile]
        for t in titles:
            cmd += ["--title", t]
        r = subprocess.run(cmd, capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    both = ("card=A network card", "other=Other things")
    for serial in (1, 2):
        code, text = tool(*both)
        check(not code and "serial %d, 3 driver(s)" % serial in text, "the tool counts the serial up", text)
    data, sig = (open(os.path.join(site, f), "rb").read() for f in ("drivers.list", "drivers.list.sig"))
    expect(0, "what it wrote is accepted", data, sig=sig, now=calendar.timegm(datetime.datetime.now(datetime.timezone.utc).timetuple()))
    whole = module("card", CARD)
    for what, titles, name, content in (
            ("a driver without a title", both[:1], None, None),
            ("a title for no driver", both + ("gone=x",), None, None),
            ("a title with a space at the end", (both[0] + " ", both[1]), None, None),
            ("the same driver twice for one interface", both, "copy.kmod", whole),
            ("a cut file", both, "card.kmod", whole[:-1]), ("a file that is no module", both, "card.kmod", bytes(500)),
            ("a module of format 1", both, "card.kmod", whole[:8] + b"\x01" + whole[9:]),
            ("no devices", both, "card.kmod", module("card", [])),
            ("65 devices", both, "card.kmod", module("card", CARD[:1] * 65)),
            ("a device with unknown fields", both, "card.kmod", module("card", [(1, 1, 0x8086, 0, 0, 0, 0, 0)])),
            ("a device with a value that does not count", both, "card.kmod", module("card", [(1, 3, 1, 2, 3, 0, 0, 0)])),
            ("a list outside the read-only data", both, "card.kmod", whole[:120] + b"\xff\xff\0\0" + whole[124:])):
        if name:
            put(name, content)
        code, text = tool(*titles)
        check(code and "c3repo: " in text and "Traceback" not in text, "the tool refuses " + what, text)
        if name == "copy.kmod":
            os.remove(os.path.join(site, name))
        put("card.kmod", whole)

print("driver lists: %d checks, %d failed" % (len(results), results.count(False)))
sys.exit(1 if False in results else 0)
