#!/usr/bin/env python3
"""Host test of the stable command line of sdk/tools/c3pkg.py (docs/packages/packages.md, "Stable CLI").   make pkg-test

Builds and signs a package the way another tool would (a subprocess, a throw-away key, a made-up program), then
checks the result byte for byte against the format, and that every failure is a non-zero exit status with exactly
one line on standard error. Needs nothing but Python; no cross compiler, no QEMU."""
import hashlib, os, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(os.path.dirname(HERE), "c3pkg.py")
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3icon, c3pkg, c3sign  # noqa: E402

checks = fails = 0


def check(ok, what, detail=""):
    global checks, fails
    checks += 1
    if not ok:
        fails += 1
        print("FAIL %s%s" % (what, ("\n     " + detail.strip()) if detail else ""))


def run(*args):
    r = subprocess.run([sys.executable, TOOL] + list(args), capture_output=True, text=True)
    return r.returncode, r.stdout, r.stderr


def entries(data):
    """(path, contents) of every file of a package, read the way the format lays them out."""
    out, at = [], 128
    for _ in range(c3pkg.HEADER.unpack_from(data)[4]):
        size, path = c3pkg.ENTRY.unpack_from(data, at)
        out.append((path.rstrip(b"\0"), data[at + c3pkg.ENTRY.size:at + c3pkg.ENTRY.size + size]))
        at += c3pkg.ENTRY.size + size
    return out


def elf(machine):
    """The smallest thing the tool accepts as app.elf: an ELF64 little-endian ET_EXEC header for that machine."""
    return b"\x7fELF\x02\x01\x01" + bytes(9) + struct.pack("<HH", 2, machine) + bytes(44)


def language(p, key):
    """Language packages: --data, one file, the "lang-" ids."""
    conf, data, out = p("lang.conf"), p("language.conf"), p("out", "lang.c3pkg")
    ok = "id = lang-demo\nname = Demo\nversion = 1.0.0\n"
    open(conf, "w").write(ok)
    open(data, "w").write("format = 1\nname = Demo\n")
    build = ["build", "--key", key, "--conf", conf, "--data", data, "-o", out]
    st, text, err = run(*build)
    check(st == 0 and "1 file(s)" in text, "build --data: a language package", text + err)
    raw = open(out, "rb").read()
    check(c3pkg.HEADER.unpack_from(raw)[5] == 4 and [n for n, _ in entries(raw)] == [b"language.conf"],
          "header flag 4, the one file language.conf")

    def refused(what, args=None, conf_text=ok, content=b"format = 1\n"):
        open(conf, "w").write(conf_text)
        open(data, "wb").write(content)
        a = list(args or build)
        a[a.index(out)] = p("refused.c3pkg")
        st, text, err = run(*a)
        check(st != 0 and err.startswith("c3pkg: ") and err.count("\n") == 1 and not os.path.exists(p("refused.c3pkg")),
              "refused: " + what, "status %d\n%s%s" % (st, text, err))

    refused("data with an app's id", conf_text=ok.replace("lang-demo", "demo"))
    refused("a program with a language id", ["build", "--key", key, "--conf", conf, "--elf", p("app.elf"), "-o", out])
    refused("over 32 KB", content=b"x" * (32 * 1024 + 1))
    refused("a program as language.conf", content=elf(183))
    refused("a color", conf_text=ok + "color = ff0000\n")
    refused("--data with --elf", build + ["--elf", p("app.elf")])
    refused("--data with --files", build + ["--files", p("files")])


def main():
    with tempfile.TemporaryDirectory(prefix="c3pkgcli") as d:
        p = lambda *n: os.path.join(d, *n)  # noqa: E731
        key, conf, out = p("keys", "test.key"), p("package.conf"), p("out", "demo.c3pkg")
        os.makedirs(p("files", "res"))
        open(p("app.elf"), "wb").write(elf(183))
        open(p("x86.elf"), "wb").write(elf(62))
        open(p("files", "res", "a.txt"), "w").write("resource\n")
        open(p("files", ".hidden"), "w").write("skipped\n")
        open(conf, "w").write("# a comment\nid = demo-app\nname = Demo App\nversion = 1.2.3\nglyph = counter\n"
                              "color = 2e9e6b\npermissions = network, clipboard\n")

        st, pub, err = run("keygen", key)
        check(st == 0 and len(pub.strip()) == 64, "keygen prints the public key", err)
        st, _, err = run("keygen", key)
        check(st != 0 and err.count("\n") == 1, "keygen never overwrites a key", err)

        inc, hexkey = p("gen", "pkg_keys.inc"), pub.strip()
        st, _, err = run("keyinc", inc, "TEST", hexkey, "vendor:" + hexkey)
        lines = open(inc).read().splitlines() if st == 0 else []
        check(len(lines) == 3 and '"TEST", false, { 0x' in lines[1] and '"TEST", true, { 0x' in lines[2],
              "keyinc: a key is a third party's unless it is marked vendor:", err + "\n".join(lines))
        st, _, err = run("keyinc", p("bad.inc"), "TEST", "owner:" + hexkey)
        check(st != 0 and err.count("\n") == 1 and not os.path.exists(p("bad.inc")), "keyinc refuses an unknown class", err)

        build = ["build", "--key", key, "--conf", conf, "--elf", p("app.elf"), "--files", p("files"), "--arch", "aarch64", "-o", out]
        st, text, err = run(*build)
        check(st == 0 and err == "" and text.count("\n") == 1 and "demo-app 1.2.3" in text, "build: status 0, one summary line", text + err)
        data = open(out, "rb").read() if os.path.exists(out) else b""
        check(len(data) > 192, "build writes the package (and creates the output directory)")
        if data:
            h = c3pkg.HEADER.unpack_from(data)
            check(h[0] == c3pkg.MAGIC and h[1] == 2 and h[2] == 1 and h[3] == len(data) and h[4] == 2, "header: magic, format, arch, size, 2 files")
            check(h[6] == (1 << 20 | 2 << 10 | 3) and h[7] == 0x2e9e6b, "header: version number and color")
            check(h[8].rstrip(b"\0") == b"demo-app" and h[9].rstrip(b"\0") == b"Demo App" and h[11].rstrip(b"\0") == b"counter", "header: id, name, glyph")
            names = [p for p, _ in entries(data)]
            check(names == [b"app.elf", b"res/a.txt"], "files: app.elf first, resources by relative path, hidden files skipped", repr(names))
            check(b"permissions" not in data and b"network" not in data, "the permissions key is not copied into the package")
            body, sig = data[:-64], data[-64:]
            seed = c3pkg.load_seed(key)
            check(sig == c3sign.sign(seed, b"c3os-package\0" + hashlib.sha256(body).digest()) and c3sign.public_key(seed).hex() == pub.strip(),
                  "signature: Ed25519 over the purpose text and the SHA-256 of everything before it")
        # the icon: drawn as text, named in package.conf, stored as icon.c3icon
        art = lambda n, first: "[%d]\n%s\n" % (n, "\n".join([first + "." * (n - len(first))] + ["." * n] * (n - 1)))  # noqa: E731
        open(p("icon.txt"), "w").write("; test icon\naccent = teal\n" + art(16, "#o.#") + art(32, "o") + art(64, "..#e"))
        open(conf, "a").write("icon = icon.txt\n")
        st, text, err = run(*build)
        data = open(out, "rb").read()
        check(st == 0 and "3 file(s)" in text, "build with an icon source named in package.conf", text + err)
        e = entries(data)
        ic = e[1][1]
        check(e[1][0] == b"icon.c3icon" and len(ic) == c3icon.ICON_BYTES and ic[:8] == b"C3IC\x03\0\0\0",
              "the icon is the file icon.c3icon, converted to format 3")
        old = c3pkg.icon_from_text(open(p("icon.txt")).read(), "icon.txt")
        check(old[:8] == b"C3IC\x02\x02\x00\x00", "source header: magic, version 2, accent 2 (teal), reserved 0")
        check(old[8:10] == b"\x5a\x05" and old[10:136] == bytes(126), "16 px mask: 2 pixels per byte, the left one in the high four bits")
        check(old[136] == 0xa0 and old[137:648] == bytes(511) and old[648:650] == b"\x00\x5e" and old[650:] == bytes(2046),
              "32 and 64 px masks follow, rows top to bottom")
        check(c3pkg.icon_ok(old) and ic == c3icon.pack(c3icon.from_v2(old)), "the package holds that icon in format 3")
        st, text, err = run("icon", p("icon.txt"), "-o", p("icon.c3icon"))
        check(st == 0 and open(p("icon.c3icon"), "rb").read() == ic, "icon: the same bytes as a file of their own", text + err)
        text = open(conf).read().replace("icon = icon.txt", "icon = icon.c3icon")
        open(conf, "w").write(text)
        st, text, err = run(*build)
        check(st == 0 and open(out, "rb").read() == data, "a binary icon named in package.conf gives the same package", text + err)
        # format 3: a picture, or a white glyph with the two colors of its tile
        c3icon.write_png(p("pic.png"), [[(200, 40, 40, 255)] * 96 for _ in range(96)])
        st, text, err = run("icon", p("pic.png"), "-o", p("pic.c3icon"))
        v3 = open(p("pic.c3icon"), "rb").read() if st == 0 else b""
        check(len(v3) == c3icon.ICON_BYTES and v3[:8] == b"C3IC\x03\0\0\0" and c3pkg.icon_ok(v3), "icon from a picture: format 3", text + err)
        check(not c3pkg.icon_ok(v3[:1032] + b"\x01" + v3[1033:]), "a pixel outside the tile is refused")
        st, text, err = run("icon", "--glyph", p("pic.png"), "--colours", "#5FB4F7", "#2C6BE0", "-o", p("glyph.c3icon"))
        check(st == 0 and c3pkg.icon_ok(open(p("glyph.c3icon"), "rb").read()), "icon from a glyph and two colors", text + err)
        st, text, err = run("info", out)
        check(st == 0 and "id demo-app" in text and "res/a.txt" in text, "info lists the package", text + err)
        st, text, err = run(*[a for a in build if a not in ("--files", p("files"), "--arch", "aarch64")])
        check(st == 0 and "2 file(s)" in text, "build without --files and --arch (aarch64 is the default)", text + err)
        st, text, err = run(*[p("x86.elf") if a == p("app.elf") else "x86_64" if a == "aarch64" else a for a in build])
        check(st == 0 and c3pkg.HEADER.unpack_from(open(out, "rb").read())[2] == 2, "build --arch x86_64", text + err)

        def refused(what, args=None, conf_text=None):
            if conf_text is not None:
                open(p("bad.conf"), "w").write(conf_text)
            a = list(args if args is not None else build)
            if conf_text is not None:
                a[a.index(conf)] = p("bad.conf")
            a[a.index(out)] = p("refused.c3pkg")
            st, text, err = run(*a)
            check(st != 0 and err.startswith("c3pkg: ") and err.count("\n") == 1 and not os.path.exists(p("refused.c3pkg")),
                  "refused with one line and no output file: " + what, "status %d\n%s%s" % (st, text, err))

        ok = "id = demo-app\nname = Demo App\nversion = 1.2.3\n"
        refused("unknown key", conf_text=ok + "colour = ff0000\n")
        refused("line without '='", conf_text=ok + "permissions\n")
        refused("missing id", conf_text="name = Demo App\nversion = 1.2.3\n")
        refused("bad id", conf_text=ok.replace("demo-app", "Demo.App"))
        refused("reserved id dev-", conf_text=ok.replace("demo-app", "dev-demo"))
        refused("reserved id file-", conf_text=ok.replace("demo-app", "file-0badcafe"))
        task = "task.sync.exec = app.elf\ntask.sync.start = timer:900\n"
        refused("task without the background permission", conf_text=ok + task)
        perm = ok + "permissions = background\n"
        refused("task that is no file of the package", conf_text=perm + task.replace("app.elf", "app.elf --sync"))
        refused("task that is a helper", conf_text=perm + task.replace("app.elf", "libexec/tool"))
        refused("task without a start", conf_text=perm + "task.sync.exec = app.elf\n")
        refused("timer under 60 s", conf_text=perm + task.replace("900", "59"))
        refused("unknown task key", conf_text=perm + task + "task.sync.user = root\n")
        refused("five tasks", conf_text=perm + "".join(task.replace("sync", n) for n in "abcde"))
        open(p("tasks.conf"), "w").write(perm + task)
        a = list(build)
        a[a.index(conf)], a[a.index(out)] = p("tasks.conf"), p("tasks.c3pkg")
        st, text, err = run(*a)
        check(st == 0 and b"sync timer:900 app.elf\n" in open(p("tasks.c3pkg"), "rb").read(), "a task is written to app.tasks", text + err)
        refused("icon file missing", conf_text=ok + "icon = nothing.txt\n")
        open(p("bad1.txt"), "w").write("accent = purple\n" + art(16, "#") + art(32, "#") + art(64, "#"))
        refused("icon with an unknown accent", conf_text=ok + "icon = bad1.txt\n")
        open(p("bad2.txt"), "w").write("accent = red\n" + art(16, "#") + art(32, "#"))
        refused("icon without the 64 px section", conf_text=ok + "icon = bad2.txt\n")
        open(p("bad3.txt"), "w").write("accent = red\n" + art(16, "#x") + art(32, "#") + art(64, "#"))
        refused("icon with an unknown character", conf_text=ok + "icon = bad3.txt\n")
        open(p("bad4.c3icon"), "wb").write(b"C3IC\x02\x09\x00\x00" + bytes(2688))
        refused("binary icon with a bad accent", conf_text=ok + "icon = bad4.c3icon\n")
        open(p("files", "icon.c3icon"), "wb").write(open(p("icon.c3icon"), "rb").read())
        refused("icon given twice", conf_text=ok + "icon = icon.txt\n")
        open(p("files", "icon.c3icon"), "wb").write(b"not an icon")
        refused("invalid icon.c3icon among the resources", conf_text=ok)
        os.remove(p("files", "icon.c3icon"))
        os.makedirs(p("files", "libexec"))
        open(p("files", "libexec", "helper"), "wb").write(elf(183))
        st, text, err = run(*build)
        check(st == 0 and b"libexec/helper" in [n for n, _ in entries(open(out, "rb").read())], "a helper in libexec", err)
        open(p("files", "libexec", "helper"), "wb").write(b"#!/bin/sh\n")
        refused("a helper that is no program", conf_text=ok)
        os.remove(p("files", "libexec", "helper"))
        open(p("files", "libexec", "Bad.sh"), "wb").write(elf(183))
        refused("a helper with a name C3_spawn does not take", conf_text=ok)
        os.remove(p("files", "libexec", "Bad.sh"))
        # shared libraries and what needs them
        open(p("files", "libexec", "WebProcess"), "wb").write(elf(183))
        open(p("lib.conf"), "w").write("id = webkit\nname = WebKit\nversion = 2.0.0\nshared-library = yes\nabi = 3\n"
                                       "jit = libexec/WebProcess\n")
        lib = [a for a in build if a not in ("--elf", p("app.elf"))]
        lib[lib.index(conf)], lib[lib.index(out)] = p("lib.conf"), p("lib.c3pkg")
        st, text, err = run(*lib)
        data = open(p("lib.c3pkg"), "rb").read() if not st else b""
        names = [n for n, _ in entries(data)] if data else []
        check(names[:1] == [b"app.deps"] and b"app.elf" not in names and b"library 3\n" in data and
              c3pkg.HEADER.unpack_from(data)[5] == 1, "a library: app.deps first, the flag, no app.elf", text + err)
        refused("a library given an --elf", build[:], conf_text=open(p("lib.conf")).read())
        open(p("files", "libexec", "webprocess"), "wb").write(elf(183))
        if len(os.listdir(p("files", "libexec"))) == 2:             # not on a file system that ignores case
            refused("two helpers that differ only in case", conf_text=ok)
            os.remove(p("files", "libexec", "webprocess"))
        os.remove(p("files", "libexec", "WebProcess"))
        open(p("needs.conf"), "w").write(ok + "depends = webkit:3 >= 2.0.0\njit = webkit:libexec/WebProcess\n")
        a = list(build)
        a[a.index(conf)], a[a.index(out)] = p("needs.conf"), p("needs.c3pkg")
        st, text, err = run(*a)
        data = open(p("needs.c3pkg"), "rb").read() if not st else b""
        check(b"depends webkit 3 2.0.0\n" in data and b"webkit:libexec/WebProcess\n" in data,
              "an app records what it needs and the jit of a library's helper", text + err)
        a = list(build)
        a[a.index(conf)], a[a.index(out)] = p("tool.conf"), p("tool.c3pkg")
        open(p("tool.conf"), "w").write(ok + "command-line = yes\n")
        st, text, err = run(*a)
        data = open(p("tool.c3pkg"), "rb").read() if not st else b""
        check(data and b"app.cli" in [n for n, _ in entries(data)] and c3pkg.HEADER.unpack_from(data)[5] == 0,
              "a command-line program holds app.cli; no header flag, so older systems still install it", text + err)
        refused("command-line that is neither yes nor no", conf_text=ok + "command-line = maybe\n")
        refused("a command-line library", conf_text=open(p("lib.conf")).read() + "command-line = yes\n")
        open(p("files", "app.cli"), "w").close()
        refused("app.cli from --files", conf_text=ok)
        os.remove(p("files", "app.cli"))
        refused("a bad depends", conf_text=ok + "depends = webkit\n")
        refused("abi without shared-library", conf_text=ok + "abi = 1\n")
        refused("jit of a library not depended on", conf_text=ok + "jit = webkit:libexec/x\n")
        # the longest path follows from the id (demo-app: 98 bytes); "+" is allowed
        deep = p("files", "n" * 63, "m" * 30 + "++a")           # 63 + 1 + 33 = 97 bytes
        os.makedirs(os.path.dirname(deep))
        for extra, fits in ((1, True), (2, False)):
            name = deep + "z" * extra
            open(name, "wb").write(b"x")
            st, text, err = run(*build)
            if fits:
                check(st == 0 and any(len(n) == 98 for n, _ in entries(open(out, "rb").read())), "a path of 98 bytes with '+'", err)
            else:
                check(st != 0 and "too long" in err and "allows 98" in err, "a path of 99 bytes is refused with the limit", err)
            os.remove(name)
        refused("bad version", conf_text=ok.replace("1.2.3", "1.2.3.4"))
        refused("bad color", conf_text=ok + "color = red\n")
        refused("missing key file", [p("no.key") if a == key else a for a in build])
        refused("missing package.conf", [p("no.conf") if a == conf else a for a in build])
        refused("missing app.elf", [p("no.elf") if a == p("app.elf") else a for a in build])
        refused("app.elf for another processor", [p("x86.elf") if a == p("app.elf") else a for a in build])
        refused("unknown architecture", ["mips" if a == "aarch64" else a for a in build])
        refused("unknown option", build + ["--compress", "yes"])

        # a system app update: app.elf and the app.sys that belongs to it, nothing else
        program, record = p("app.elf"), p("app.sys")
        def write_record(ident="demo-app", version=1 << 20 | 2 << 10 | 3, machine=1, size=os.path.getsize(program)):
            head = c3pkg.RECORD_HEAD.pack(b"SENAPPS1", 1, 96, 1, version, machine, 0, size, ident.encode(), b"")
            open(record, "wb").write(head + bytes(32 + 64))
        open(conf, "w").write("id = demo-app\nname = Demo App\nversion = 1.2.3\n")
        system = ["build", "--key", key, "--conf", conf, "--elf", program, "--record", record, "-o", out]
        write_record()
        st, text, err = run(*system)
        data = open(out, "rb").read() if st == 0 else b""
        check(st == 0 and c3pkg.HEADER.unpack_from(data)[5] == c3pkg.FLAG_SYSAPP
              and [n for n, _ in entries(data)] == [b"app.elf", b"app.sys"], "a system app update holds its two files", err)
        for what, wrong in (("id", {"ident": "other"}), ("version", {"version": 1 << 20}), ("processor", {"machine": 2}),
                            ("size", {"size": 1})):
            write_record(**wrong)
            refused("app.sys of another " + what, system)
        write_record()
        refused("--record with --files", system + ["--files", p("files")])
        refused("required option left out", [a for a in build if a not in ("--key", key)])
        language(p, key)
    print("pkg cli: %d checks, %d failed" % (checks, fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
