#!/usr/bin/env python3
"""Make the signed list of a package repository (docs/packages/repositories.md). Needs only Python 3.

    c3repo.py build <folder> --key <key file> --name <name> --owner <owner>
                   [--days 365] [--signer <public key hex>]... [--next-key <public key hex>] [--serial N]

Reads the .c3pkg files of the folder and writes repo.list and repo.list.sig beside them; the folder is then the
repository, on any web server that speaks https. --signer names the keys that signed the packages (default: the
list's own key, --key). The serial is one more than that of the repo.list that is there, unless --serial is given.
A key file is what "c3pkg.py keygen" makes.

    c3repo.py drivers <folder> --key <key file> [--title <driver>=<name>]... [--days 365] [--serial N]

Offers drivers (docs/drivers/missing-drivers.md), in any repository: reads the driver modules (.kmod) of the folder and writes
drivers.list and drivers.list.sig. --title is what a user is shown and needed for every driver, since a module has no
such text; everything else comes from the module. Its signature is not checked here: the kernel does that. The key is the one
that signs repo.list; the modules are signed by one of its signers (tools/kmod.py)."""
import datetime, hashlib, os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg   # noqa: E402
import c3sign  # noqa: E402
import c3version  # noqa: E402

PURPOSE = b"c3os-repository\0"
LIST_MAX, PACKAGES_MAX, SIGNERS_MAX = 256 * 1024, 512, 4           # sdk/include/repo_list.h
ARCH_NAMES = {v[0]: k for k, v in c3pkg.ARCHS.items()}
DRIVERS_PURPOSE = b"meoos-driver-list\0"
DRIVERS_MAX, DEVICES_MAX = 64, 64                                  # sdk/include/driver_list.h
KMOD_HEADER = struct.Struct("<8s12I32s32s2I")                      # struct kmod_header, include/kmod.h
KMOD_FORMAT, KMOD_FILE_MAX, KMOD_PAGE, KMOD_SIG = 2, 1 << 20, 4096, 64
KMOD_IMPORT, KMOD_RELOC = 48, 16
DEVICE = struct.Struct("<BBHHBBBB")                                # struct driver_device, include/driver.h


def die(msg):
    sys.exit("c3repo: " + msg)


def describe(path):
    """(id, version, abi, arch, size, installed size, sha256, [(library id, abi)], name) of a package file."""
    size = os.path.getsize(path)
    sha, head, abi, needs = hashlib.sha256(), b"", 0, []
    with open(path, "rb") as f:
        head = f.read(c3pkg.HEADER.size)
        if len(head) != c3pkg.HEADER.size:
            die("%s is not a package" % path)
        magic, fmt, arch, total, n, flags, _, _, pid, name, ver, _, _ = c3pkg.HEADER.unpack(head)
        if magic != c3pkg.MAGIC or fmt != c3pkg.FORMAT or total != size or arch not in ARCH_NAMES:
            die("%s is not a package this tool knows" % path)
        if flags & c3pkg.FLAG_SYSAPP:
            die("%s is a system app update: a repository does not offer those" % path)
        if flags & c3pkg.FLAG_DEPS:
            length, name = c3pkg.ENTRY.unpack(f.read(c3pkg.ENTRY.size))
            text = f.read(min(length, 256))
            if name.split(b"\0")[0] != c3pkg.DEPS_NAME.encode():
                die("%s: app.deps is not the first entry" % path)
            m = re.match(rb"library (\d+)\n", text)
            abi = int(m.group(1)) if m else 0
            needs = [(i.decode(), int(a)) for i, a in re.findall(rb"^depends (\S+) (\d+)", text, re.M)]
        f.seek(0)
        for block in iter(lambda: f.read(1 << 20), b""):
            sha.update(block)
    text_of = lambda b: b.split(b"\0")[0].decode()                 # noqa: E731
    installed = size - c3pkg.HEADER.size - c3pkg.SIG_LEN - n * c3pkg.ENTRY.size
    return text_of(pid), text_of(ver), abi, ARCH_NAMES[arch], size, installed, sha.hexdigest(), needs, text_of(name)


def hex_key(s):
    if not re.fullmatch(r"[0-9a-f]{64}", s):
        die("a public key is 64 lower-case hex digits: %r" % s)
    return s


def plain(what, s, limit):
    if not s or len(s) >= limit or any(not 0x20 <= ord(c) <= 0x7e for c in s):
        die("%s must be 1 to %d characters of printable ASCII" % (what, limit - 1))
    return s


def make_list(folder, seed, name, owner, serial, expires, signers, next_key=None):
    """The bytes of repo.list for the packages of the folder."""
    key = c3sign.public_key(seed).hex()
    lines = ["senos-repo 1", "name " + plain("name", name, 32), "owner " + plain("owner", owner, 64),
             "serial %d" % serial, "expires " + expires.isoformat(), "key " + key]
    if next_key:
        lines.append("next-key " + hex_key(next_key))
    if len(signers) > SIGNERS_MAX:
        die("at most %d signers" % SIGNERS_MAX)
    lines += ["signer " + hex_key(s) for s in signers or [key]]
    files = sorted(f for f in os.listdir(folder) if f.endswith(".c3pkg"))
    if len(files) > PACKAGES_MAX:
        die("at most %d packages" % PACKAGES_MAX)
    seen = set()
    for f in files:
        if not re.fullmatch(r"[A-Za-z0-9_+-][A-Za-z0-9._+-]{0,62}", f) or len(f) > 63:
            die("a package file is named with letters, digits and . _ + -, at most 63: %r" % f)
        pid, ver, abi, arch, size, installed, sha, needs, title = describe(os.path.join(folder, f))
        if (pid, arch) in seen:
            die("two files hold %s for %s: a repository offers one version of a package" % (pid, arch))
        seen.add((pid, arch))
        if abi and f != pid + ".c3pkg":
            die("the file of a library is named <id>.c3pkg, where the installer looks for it: %r holds %s" % (f, pid))
        lines.append("package %s %s %d %s %d %d %s %s" % (pid, ver, abi, arch, size, installed, sha, f))
        if not abi:
            lines.append("title " + plain("the name of app %s" % pid, title, 32))
        lines += ["needs %s %d" % n for n in needs]
    data = "".join(x + "\n" for x in lines).encode()
    if len(data) > LIST_MAX:
        die("the list is over %d KiB" % (LIST_MAX // 1024))
    return data


def sign_list(seed, data):
    return c3sign.sign(seed, PURPOSE + hashlib.sha256(data).digest())


def device_line(raw, path):
    """The line for one entry of a module's device list."""
    bus, fields, vendor, device, cls, sub, proto, zero = DEVICE.unpack(raw)
    name, ids, triple = {1: "pci", 2: "usb"}.get(bus), "%04x:%04x" % (vendor, device), "%02x.%02x.%02x" % (cls, sub, proto)
    if not zero:
        if name and fields == 3 and not (cls or sub or proto):
            return "device %s %s" % (name, ids)
        if name and fields == 28 and not (vendor or device):
            return "device %s class %s" % (name, triple)
        if bus == 2 and fields == 29 and not device:
            return "device usb %04x class %s" % (vendor, triple)
        if bus == 3 and fields == 2 and device and not (vendor or cls or sub or proto):
            return "device virtio %d" % device
    die("%s: a device this tool has no line for: %s" % (path, raw.hex()))


def describe_module(path):
    """(name, version, arch, interface, size, sha256, [device lines]) of a driver module."""
    with open(path, "rb") as f:
        data = f.read(KMOD_FILE_MAX + 1)
    if not KMOD_HEADER.size + KMOD_SIG <= len(data) <= KMOD_FILE_MAX:
        die("%s is not a driver module" % path)
    (magic, fmt, hsize, arch, flags, text, rodata, init, _, _, imports, relocs, ver, interface, name, devices,
     count) = KMOD_HEADER.unpack_from(data)
    if magic != b"MEOKMOD1" or fmt != KMOD_FORMAT or hsize != KMOD_HEADER.size or flags or arch not in ARCH_NAMES:
        die("%s is not a driver module this tool knows" % path)
    if len(data) != hsize + text + rodata + init + imports * KMOD_IMPORT + relocs * KMOD_RELOC + KMOD_SIG:
        die("%s: the file has not the length its header says" % path)
    name, _, rest = name.partition(b"\0")
    if not re.fullmatch(rb"[a-z0-9_]{1,31}", name) or rest.strip(b"\0"):
        die("%s: bad driver name" % path)
    at = devices - (text + KMOD_PAGE - 1) // KMOD_PAGE * KMOD_PAGE  # in the image, rodata starts on a page
    if not 0 < count <= DEVICES_MAX or at < 0 or at + count * DEVICE.size > rodata:
        die("%s: bad list of devices" % path)
    at += hsize + text
    lines = [device_line(data[at + i * DEVICE.size:at + (i + 1) * DEVICE.size], path) for i in range(count)]
    if ver < c3version.PLAIN_BELOW:
        die("%s: the version is not X.Y.Z" % path)
    return (name.decode(), c3version.text(ver), ARCH_NAMES[arch], interface.hex(), len(data),
            hashlib.sha256(data).hexdigest(), lines)


def make_driver_list(folder, serial, expires, titles):
    """The bytes of drivers.list for the modules of the folder."""
    lines = ["senos-drivers 1", "serial %d" % serial, "expires " + expires.isoformat()]
    files = sorted(f for f in os.listdir(folder) if f.endswith(".kmod"))
    if len(files) > DRIVERS_MAX:
        die("at most %d driver modules" % DRIVERS_MAX)
    seen, names = set(), set()
    for f in files:
        if not re.fullmatch(r"[A-Za-z0-9_+-][A-Za-z0-9._+-]{0,62}", f):
            die("a module file is named with letters, digits and . _ + -, at most 63: %r" % f)
        name, ver, arch, interface, size, sha, devices = describe_module(os.path.join(folder, f))
        if (name, arch, interface) in seen:
            die("two files hold %s for %s and the same kernel interface" % (name, arch))
        seen.add((name, arch, interface))
        names.add(name)
        if name not in titles:
            die("--title %s=<name> is required" % name)
        if titles[name] != titles[name].strip():
            die("the title of %s starts or ends with a space" % name)
        lines += ["driver %s %s %s %s %d %s %s" % (name, ver, arch, interface, size, sha, f),
                  "title " + plain("the title of %s" % name, titles[name], 48)] + devices
    if set(titles) - names:
        die("--title for a driver that is not in the folder: %s" % ", ".join(sorted(set(titles) - names)))
    data = "".join(x + "\n" for x in lines).encode()
    if len(data) > LIST_MAX:
        die("the list is over %d KiB" % (LIST_MAX // 1024))
    return data


def sign_driver_list(seed, data):
    return c3sign.sign(seed, DRIVERS_PURPOSE + hashlib.sha256(data).digest())


def next_serial(path, given):
    """The serial asked for, or one more than that of the list that is there."""
    if given is not None:
        serial = int(given)
    else:
        old = re.search(rb"^serial (\d+)$", open(path, "rb").read(), re.M) if os.path.exists(path) else None
        serial = int(old.group(1)) + 1 if old else 1
    if not 0 < serial <= 0xffffffff:
        die("the serial is a number from 1")
    return serial


def drivers_main(folder, rest):
    opt, titles = {"--days": "365"}, {}
    while rest:
        k = rest.pop(0)
        if k not in ("--key", "--title", "--days", "--serial") or not rest:
            die("bad or incomplete argument %r" % k)
        v = rest.pop(0)
        if k == "--title":
            name, eq, title = v.partition("=")
            if not eq or name in titles:
                die("--title is <driver>=<name>, once for each driver: %r" % v)
            titles[name] = title
        else:
            opt[k] = v
    if "--key" not in opt:
        die("--key is required")
    out = os.path.join(folder, "drivers.list")
    serial = next_serial(out, opt.get("--serial"))
    expires = datetime.datetime.now(datetime.timezone.utc).date() + datetime.timedelta(days=int(opt["--days"]))
    seed = c3pkg.load_seed(opt["--key"])
    data = make_driver_list(folder, serial, expires, titles)
    open(out, "wb").write(data)
    open(out + ".sig", "wb").write(sign_driver_list(seed, data))
    print("%s: serial %d, %d driver(s), until %s" % (out, serial, data.count(b"\ndriver "), expires))


def main():
    a = sys.argv[1:]
    if len(a) >= 2 and a[0] == "drivers":
        return drivers_main(a[1], a[2:])
    if len(a) < 2 or a[0] != "build":
        sys.exit(__doc__)
    folder, opt, signers = a[1], {"--days": "365"}, []
    rest = a[2:]
    while rest:
        k = rest.pop(0)
        if k not in ("--key", "--name", "--owner", "--days", "--signer", "--next-key", "--serial") or not rest:
            die("bad or incomplete argument %r" % k)
        v = rest.pop(0)
        if k == "--signer":
            signers.append(v)
        else:
            opt[k] = v
    for k in ("--key", "--name", "--owner"):
        if k not in opt:
            die("%s is required" % k)
    out = os.path.join(folder, "repo.list")
    serial = next_serial(out, opt.get("--serial"))
    expires = datetime.datetime.now(datetime.timezone.utc).date() + datetime.timedelta(days=int(opt["--days"]))
    seed = c3pkg.load_seed(opt["--key"])
    data = make_list(folder, seed, opt["--name"], opt["--owner"], serial, expires, signers, opt.get("--next-key"))
    open(out, "wb").write(data)
    open(out + ".sig", "wb").write(sign_list(seed, data))
    print("%s: serial %d, %d package(s), until %s, key fingerprint %s" %
          (out, serial, data.count(b"\npackage "), expires, hashlib.sha256(c3sign.public_key(seed)).hexdigest()[:32]))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as e:
        die(str(e))
