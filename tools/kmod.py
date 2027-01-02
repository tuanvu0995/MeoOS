#!/usr/bin/env python3
"""Loadable driver modules (docs/drivers/driver-modules.md, include/kmod.h).

    tools/kmod.py interface <preprocessed kernel/module_exports.c> <out.c>
        the C file with kmod_interface[]: the SHA-256 of everything a module may rely on
    tools/kmod.py build --name <name> --interface <out.c> --key <vendor key> -o <file.kmod> <object>
        turn a relocatable object (ld -r -T tools/kmod.ld) into a signed module
    tools/kmod.py headers --name <name> <module_exports.c.d> <driver .d>...
        fail if the driver includes a header that the interface hash does not cover and that is not its own"""
import argparse, hashlib, os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3sign  # noqa: E402

MAGIC, FORMAT, HEADER, PAGE, BSS_ALIGN = b"MEOKMOD1", 2, 128, 4096, 64
PURPOSE = b"meoos-driver-module\0"
SELF, IMPORT_MAX, NAME_MAX = 0xffff, 48, 32
MAX_FILE, MAX_IMAGE = 1 << 20, 512 << 10
DEVICES_MAX = 64
EM_X86_64 = 62
# ELF relocation -> ours. A call through PLT32 is a plain PC32 here: there is no PLT.
RELOCS = {1: 1, 11: 2, 2: 3, 4: 3}
SECTIONS = (".text", ".rodata", ".data", ".bss")
SHF_ALLOC, SHT_NOBITS, SHT_SYMTAB, SHT_RELA = 2, 8, 2, 4
VERSION_LINE = re.compile(rb"^#define (C3OS_VERSION|C3OS_SYSVER)\b")


def fail(text):
    sys.exit("kmod: " + text)


def up(n, to):
    return (n + to - 1) // to * to


def write_changed(path, data):
    if os.path.exists(path) and open(path, "rb").read() == data:
        return
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def interface(source, out):
    lines = open(source, "rb").read().splitlines()
    text = b"\n".join(l for l in lines if l.strip() and not VERSION_LINE.match(l))
    digest = hashlib.sha256(text).digest()
    write_changed(out, ("/* made by tools/kmod.py */\n#include \"kmod.h\"\nconst uint8_t kmod_interface[32] = { %s };\n"
                        % ", ".join("0x%02x" % b for b in digest)).encode())


def read_exports(path):
    """The names in the table of kernel/module_exports.c, from its preprocessed text"""
    names = set(re.findall(r'\{ "(\w+)", (?:\(const void \*\))?&\1 \}', open(path).read()))
    if not names:
        fail("%s has no table of exported functions" % path)
    return names


def read_interface(path):
    digest = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})\b", open(path).read()))
    if len(digest) != 32:
        fail("%s has no interface hash" % path)
    return digest


class Object:
    def __init__(self, path):
        self.b = b = open(path, "rb").read()
        if b[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<HH", b, 16) != (1, EM_X86_64):
            fail("%s is not an x86-64 relocatable object" % path)
        off = struct.unpack_from("<Q", b, 40)[0]
        size, count, names = struct.unpack_from("<HHH", b, 58)
        self.sections = [struct.unpack_from("<IIQQQQIIQQ", b, off + i * size) for i in range(count)]
        table = self.data(names)
        self.names = [self.string(table, s[0]) for s in self.sections]
        self.symbols = []
        for i, s in enumerate(self.sections):
            if s[1] == SHT_SYMTAB:
                strings, syms = self.data(s[6]), self.data(i)
                for at in range(0, len(syms), 24):
                    name, info, _, shndx, value, _ = struct.unpack_from("<IBBHQQ", syms, at)
                    self.symbols.append((self.string(strings, name), info & 15, shndx, value))

    def data(self, i):
        s = self.sections[i]
        return b"" if s[1] == SHT_NOBITS else self.b[s[4]:s[4] + s[5]]

    @staticmethod
    def string(table, at):
        return table[at:table.index(b"\0", at)].decode()


def build(args):
    o = Object(args.object)
    index = {}
    for i, s in enumerate(o.sections):
        if not s[2] & SHF_ALLOC or not s[5]:
            continue
        if o.names[i] not in SECTIONS:
            fail("section %s (%d bytes) has no place in a module" % (o.names[i], s[5]))
        if s[8] > (BSS_ALIGN if o.names[i] == ".bss" else PAGE):
            fail("section %s wants an alignment of %d" % (o.names[i], s[8]))
        index[o.names[i]] = i
    part = {n: o.data(index[n]) if n in index else b"" for n in SECTIONS[:3]}
    bss = o.sections[index[".bss"]][5] if ".bss" in index else 0
    base = {".text": 0, ".rodata": up(len(part[".text"]), PAGE)}
    base[".data"] = up(base[".rodata"] + len(part[".rodata"]), PAGE)
    base[".bss"] = up(base[".data"] + len(part[".data"]), BSS_ALIGN)
    if base[".bss"] + bss > MAX_IMAGE:
        fail("the module needs %d bytes of memory, %d is the limit" % (base[".bss"] + bss, MAX_IMAGE))

    def place(symbol):
        name, _, shndx, value = symbol
        if shndx >= len(o.sections) or o.names[shndx] not in base:
            fail("symbol %s has no place in the module" % (name or shndx))
        return base[o.names[shndx]] + value

    driver = [s for s in o.symbols if s[0] == "module_driver" and s[2]]
    if len(driver) != 1 or o.names[driver[0][2]] != ".rodata":
        fail("a module has exactly one DRIVER() (include/driver.h)")
    imports, relocs = [], []
    for i, s in enumerate(o.sections):
        if s[1] != SHT_RELA or not o.sections[s[7]][2] & SHF_ALLOC:
            continue
        where = o.names[s[7]]
        rows = o.data(i)
        for at in range(0, len(rows), 24):
            offset, info, addend = struct.unpack_from("<QQq", rows, at)
            kind, symbol = info & 0xffffffff, o.symbols[info >> 32]
            if kind not in RELOCS:
                fail("relocation type %d in %s is not supported" % (kind, where))
            if symbol[2]:
                number, addend = SELF, addend + place(symbol)
            else:
                if symbol[0] not in imports:
                    imports.append(symbol[0])
                number = imports.index(symbol[0])
            relocs.append((base[where] + offset, RELOCS[kind], number, addend))
    missing = sorted(set(imports) - read_exports(args.exports))
    if missing:
        fail("%s uses %s, which kernel/module_exports.c does not export" % (args.name, ", ".join(missing)))
    relocs.sort()
    # struct driver (include/driver.h): name, kind, order, start, devices, ndevices
    described = place(driver[0])
    listed = [r for r in relocs if r[0] == described + 24]
    at = described - base[".rodata"] + 32
    count = struct.unpack_from("<I", part[".rodata"], at)[0]
    if len(listed) != 1 or listed[0][2] != SELF:
        fail("DRIVER() needs the list of its devices, a constant array of this module")
    if not 0 < count <= DEVICES_MAX:
        fail("%d devices, 1 to %d are possible" % (count, DEVICES_MAX))
    name = args.name.encode()
    if not 0 < len(name) < NAME_MAX or any(len(n) >= IMPORT_MAX for n in imports):
        fail("a name is too long")
    said = [r[3] - base[".rodata"] for r in relocs if r[0] == described and r[2] == SELF]
    if len(said) != 1 or not part[".rodata"].startswith(name + b"\0", max(said[0], 0)):
        fail("DRIVER() does not have the name %s" % args.name)
    header = MAGIC + struct.pack("<12I", FORMAT, HEADER, args.arch, 0, len(part[".text"]), len(part[".rodata"]),
                                 len(part[".data"]), bss, described, len(imports), len(relocs), args.version)
    header += read_interface(args.interface) + name.ljust(NAME_MAX, b"\0")
    header += struct.pack("<2I", listed[0][3], count)
    assert len(header) == HEADER
    body = header + part[".text"] + part[".rodata"] + part[".data"]
    body += b"".join(n.encode().ljust(IMPORT_MAX, b"\0") for n in imports)
    body += b"".join(struct.pack("<IHHq", *r) for r in relocs)
    signed = body + c3sign.sign(c3sign.load_seed(args.key), PURPOSE + hashlib.sha256(body).digest())
    if len(signed) > MAX_FILE:
        fail("the module is %d bytes, %d is the limit" % (len(signed), MAX_FILE))
    with open(args.o, "wb") as f:
        f.write(signed)
    print("kmod: %s, %d bytes, %d of code, %d imports, %d relocations" %
          (args.name, len(signed), len(part[".text"]), len(imports), len(relocs)))


def headers(name, exports, drivers):
    def read(path):
        words = open(path).read().replace("\\\n", " ").split("\n\n")[0].split(":", 1)[1].split()
        return {os.path.normpath(w) for w in words if w.endswith((".h", ".inc"))}
    covered = read(exports)
    for d in drivers:
        for h in sorted(read(d) - covered):
            own = r"drivers/intel/[\w-]*\.h$" if name in ("intel_gpu", "intel_gen8") else r"drivers/(\w+/)?%s[\w-]*\.h$" % re.escape(name)
            if not re.match(own, h):
                fail("%s uses %s, which the interface hash does not cover: include it in kernel/module_exports.c" % (d, h))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    p = sub.add_parser("interface")
    p.add_argument("source")
    p.add_argument("out")
    p = sub.add_parser("build")
    for a in ("--name", "--interface", "--exports", "--key", "-o"):
        p.add_argument(a, required=True)
    p.add_argument("--arch", type=int, required=True, help="pkg_native_arch() of the kernel")
    p.add_argument("--version", type=int, required=True, help="of the driver, as C3OS_SYSVER; above 0")
    p.add_argument("object")
    p = sub.add_parser("headers")
    p.add_argument("--name", required=True)
    p.add_argument("exports")
    p.add_argument("drivers", nargs="+")
    args = ap.parse_args()
    if args.command == "interface":
        interface(args.source, args.out)
    elif args.command == "build":
        build(args)
    else:
        headers(args.name, args.exports, args.drivers)


if __name__ == "__main__":
    main()
