#!/usr/bin/env python3
"""Repository lists on the host: what tools/c3repo.py writes and sdk/lib/repo_list.c accepts and refuses.

    repo_test.py <the program built from repo_test.c>"""
import calendar, datetime, os, random, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg   # noqa: E402
import c3repo  # noqa: E402
import c3sign  # noqa: E402

PROG = sys.argv[1]
results = []


def check(ok, what, detail=""):
    results.append(ok)
    if not ok:
        print("FAIL %s\n     %s" % (what, detail))


with tempfile.TemporaryDirectory() as d:
    seed, other = os.urandom(32), os.urandom(32)
    pub, pub2 = c3sign.public_key(seed).hex(), c3sign.public_key(other).hex()
    elf = b"\x7fELF\x02\x01" + bytes(10) + (2).to_bytes(2, "little") + (183).to_bytes(2, "little") + bytes(100)
    open(os.path.join(d, "demo.c3pkg"), "wb").write(
        c3pkg.pack({"id": "demo", "name": "Demo", "version": "1.2.3"}, [("app.elf", elf)], seed))
    open(os.path.join(d, "somelib.c3pkg"), "wb").write(
        c3pkg.pack({"id": "somelib", "name": "Lib", "version": "2.0.0"}, [("app.deps", b"library 7\n"), ("lib/a.so", b"x")], seed))
    open(os.path.join(d, "two.c3pkg"), "wb").write(
        c3pkg.pack({"id": "two", "name": "Two", "version": "1.0.0"},
                   [("app.deps", b"depends somelib 7\ndepends other 2 1.0.0\n"), ("app.elf", elf)], seed))
    day = datetime.date(2028, 2, 29)
    after = calendar.timegm((2028, 3, 1, 0, 0, 0))
    good = c3repo.make_list(d, seed, "Example", "Some One", 5, day, [])

    def run(data, sig=None, pinned="-", nxt="-", serial=0, now=after - 1):
        open(os.path.join(d, "l"), "wb").write(data)
        open(os.path.join(d, "s"), "wb").write(sig or c3repo.sign_list(seed, data))
        r = subprocess.run([PROG, os.path.join(d, "l"), os.path.join(d, "s"), pinned, nxt, str(serial), str(now)],
                           capture_output=True, text=True)
        if r.returncode:
            return "crash", r.stdout + r.stderr
        return int(r.stdout.split()[1]), r.stdout

    def expect(code, what, *args, **kw):
        got, out = run(*args, **kw)
        check(got == code, what, "wanted %s, got %s\n%s" % (code, got, out))
        return out

    out = expect(0, "a list the tool made is accepted", good)
    check("list Example|Some One|5|%d|1|3|" % after in out and "package demo 1.2.3 0 1 " in out
          and "package somelib 2.0.0 7 1 " in out and "two.c3pkg needs somelib:7 needs other:2\n" in out,
          "its facts, packages and what each needs", out)
    expect(-1, "refused: needs before any package", good.replace(b"package demo", b"needs a 1\npackage demo"))
    check(b"\ntitle Demo\n" in good, "an app's name is listed after its package", good)
    expect(-1, "refused: a title before any package", good.replace(b"package demo", b"title x\npackage demo"))
    expect(-1, "refused: two titles", good.replace(b"title Demo\n", b"title Demo\ntitle Demo\n"))
    expect(-1, "refused: a title that is not ASCII", good.replace(b"title Demo", "title D\u00e9mo".encode()))
    expect(-1, "refused: five needs", good + b"needs a 1\n" * 3)
    expect(0, "with the pinned key", good, pinned=pub)
    expect(0, "with the announced next key", good, pinned=pub2, nxt=pub)
    expect(-3, "another key than the pinned one", good, pinned=pub2)
    expect(-2, "signed by somebody else", good, sig=c3repo.sign_list(other, good))
    expect(-2, "changed after signing", good.replace(b"Some One", b"Some 0ne"), sig=c3repo.sign_list(seed, good))
    expect(-4, "an older serial", good, serial=6)
    expect(0, "the same serial", good, serial=5)
    expect(-5, "on the day after it expired", good, now=after)
    expect(-6, "without a date", good, now=0)
    for what, bad in (
            ("empty", b""), ("another version", good.replace(b"senos-repo 1", b"senos-repo 2")),
            ("no newline at the end", good[:-1]), ("an unknown line", good + b"mirror x\n"),
            ("a header out of order", good.replace(b"name Example\nowner Some One\n", b"owner Some One\nname Example\n")),
            ("a path as file name", good.replace(b"demo.c3pkg", b"a/demo.c3pkg")),
            ("a hidden file name", good.replace(b"demo.c3pkg", b".demo.c3pkg")),
            ("a bad id", good.replace(b"package demo", b"package De.mo")),
            ("a bad date", good.replace(b"2028-02-29", b"2027-02-29")),
            ("serial zero", good.replace(b"serial 5", b"serial 0")),
            ("a signer after a package", good + b"signer " + pub.encode() + b"\n"),
            ("a control character", good.replace(b"Some One", b"Some\x1bOne")),
            ("a line too long", good.replace(b"Some One", b"x" * 400)),
            ("an owner too long", good.replace(b"Some One", b"x" * 64)),
            ("a name outside ASCII", good.replace(b"name Example", "name Ex\u0430mple".encode())),
            ("five signers", good.replace(b"signer ", (b"signer " + pub.encode() + b"\n") * 4 + b"signer ")),
            ("513 packages", good + good[good.index(b"package demo"):good.index(b"package somelib")] * 512)):
        expect(-1, "refused: " + what, bad)
    # random damage is refused or accepted, never a crash (the sanitisers are on)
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
    folder = os.path.join(d, "site")
    os.makedirs(folder)
    keyfile = os.path.join(d, "key")
    open(keyfile, "w").write(seed.hex())
    tool = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "c3repo.py")
    cmd = [sys.executable, tool, "build", folder, "--key", keyfile, "--name", "Example", "--owner", "Me"]
    for serial in (1, 2):
        r = subprocess.run(cmd, capture_output=True, text=True)
        check(r.returncode == 0 and "serial %d," % serial in r.stdout, "the tool counts the serial up", r.stdout + r.stderr)

print("repo lists: %d checks, %d failed" % (len(results), results.count(False)))
sys.exit(1 if False in results else 0)
