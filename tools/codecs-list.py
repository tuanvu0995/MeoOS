#!/usr/bin/env python3
"""Make the pinned lists of the codec add-on (docs/packages/codecs.md): which Debian files a computer downloads to get FFmpeg.

    python3 tools/codecs-list.py --snapshot 20261225T000000Z --keyring <keys.gpg> [--arch arm64] [--cache <dir>] \
        -o codecs/ffmpeg63-amd64.list --gstreamer codecs/gstlibav-amd64.list

On a developer's computer; needs Python 3 and gpg. The index of the snapshot is used only if the signature of its
InRelease verifies against --keyring (Debian's archive keys, binary form) and the index has the checksum it states.

The list names every library the three FFmpeg libraries load, found by following DT_NEEDED from them, under the name
the loader asks for, and the Debian packages those come from. A computer checks every package and every file it
takes out of one against this list, so nothing of Debian's signatures is needed there. No Debian file goes into the
repository. --cache keeps the downloads between two runs; without it they are deleted.

The second list is the part for the browser's engine (--gstreamer): GStreamer's FFmpeg plugin and what it loads beyond
the first list and beyond what the engine brings (PROVIDED)."""
import argparse, hashlib, io, lzma, os, posixpath, shutil, struct, subprocess, sys, tarfile, tempfile, urllib.request

SUITE = "forky"
# Debian's name of an architecture: (the machine's name, the folder of its libraries, its loader)
ARCHES = {"amd64": ("x86_64", "x86_64-linux-gnu", "ld-linux-x86-64.so.2"),
          "arm64": ("aarch64", "aarch64-linux-gnu", "ld-linux-aarch64.so.1")}
ROOTS = ("libavcodec.so.63", "libavutil.so.61", "libswresample.so.7")
ROOT_PACKAGES = ("libavcodec63", "libavutil61", "libswresample7")
PLUGIN = "libgstlibav.so"
PLUGIN_PACKAGE = "gstreamer1.0-libav"
# What the process that loads the plugin has of its own (the engine package "webkit"): glibc, GStreamer and its base
# libraries, and the TLS and Kerberos libraries a web engine cannot do without. Neither they nor what only they need
# goes into the second list.
PROVIDED = ("libc6", "libgstreamer1.0-0", "libgstreamer-plugins-base1.0-0", "libgnutls30t64", "libssl3t64",
            "libgssapi-krb5-2")


def die(why):
    sys.exit("codecs-list: " + why)


def fetch(url, path, sha=None):
    if not (os.path.exists(path) and (sha is None or digest(path) == sha)):
        with urllib.request.urlopen(url, timeout=120) as r, open(path, "wb") as f:
            shutil.copyfileobj(r, f)
    if sha and digest(path) != sha:
        die("%s does not have the checksum the index states" % url)
    return path


def digest(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def index(base, arch, cache, keyring):
    """{name: fields} of the suite's binary packages, checked against the signed InRelease."""
    release = fetch(base + "/dists/%s/InRelease" % SUITE, os.path.join(cache, "InRelease"))
    signed = os.path.join(cache, "Release")
    if os.path.exists(signed):
        os.unlink(signed)
    # gpg writes out exactly what was signed. Testing is signed by several keys: one good signature is enough.
    home = tempfile.mkdtemp(prefix="codecs-gpg-")
    try:
        r = subprocess.run(["gpg", "--homedir", home, "--batch", "--no-default-keyring", "--keyring",
                            os.path.abspath(keyring), "--status-fd", "2", "--output", signed, "--decrypt", release],
                           capture_output=True, text=True)
    finally:
        subprocess.run(["gpgconf", "--homedir", home, "--kill", "all"], capture_output=True)
        shutil.rmtree(home, ignore_errors=True)
    if "GOODSIG" not in r.stderr or "BADSIG" in r.stderr or not os.path.exists(signed):
        die("the signature of InRelease does not verify")
    name = "main/binary-%s/Packages.xz" % arch
    lines = open(signed, encoding="utf-8").read().split("\nSHA256:\n", 1)[1].split("\n")
    want = next((l.split()[0] for l in lines if l.startswith(" ") and l.split()[-1] == name), None)
    if not want:
        die("InRelease names no " + name)
    packed = fetch("%s/dists/%s/%s" % (base, SUITE, name), os.path.join(cache, "Packages.xz"), want)
    out = {}
    for stanza in lzma.open(packed).read().decode().split("\n\n"):
        d = {}
        for line in stanza.split("\n"):
            if line and line[0] != " ":
                k, _, v = line.partition(": ")
                d[k] = v
        if "Package" in d:
            out[d["Package"]] = d
    return out


def candidates(packages, roots):
    """The packages Debian's own dependencies reach from `roots`: where every needed file is."""
    provides = {}
    for n, d in packages.items():
        for p in d.get("Provides", "").split(","):
            if p.strip():
                provides.setdefault(p.split()[0], []).append(n)
    seen, todo = set(), list(roots)
    while todo:
        n = todo.pop()
        if n in seen:
            continue
        seen.add(n)
        for dep in (packages[n].get("Pre-Depends", "") + "," + packages[n].get("Depends", "")).split(","):
            for alt in (a.split()[0].split(":")[0] for a in dep.split("|") if a.strip()):
                if alt in packages or alt in provides:
                    todo.append(alt if alt in packages else sorted(provides[alt])[0])
                    break
    return sorted(seen)


def deb_files(path):
    """({path: bytes} of the regular files, {path: target} of the links) of a .deb's data.tar.xz."""
    data = open(path, "rb").read()
    if data[:8] != b"!<arch>\n":
        die("%s is no ar archive" % path)
    at = 8
    while at + 60 <= len(data):
        name, size = data[at:at + 16].decode().strip().rstrip("/"), int(data[at + 48:at + 58])
        body = data[at + 60:at + 60 + size]
        at += 60 + size + (size & 1)
        if name.startswith("data.tar"):
            if name != "data.tar.xz":
                die("%s: %s; the device reads data.tar.xz only" % (path, name))
            files, links = {}, {}
            with tarfile.open(fileobj=io.BytesIO(body), mode="r:xz") as tar:
                for m in tar:
                    where = posixpath.normpath(m.name)
                    if m.isfile():
                        files[where] = tar.extractfile(m).read()
                    elif m.issym():
                        links[where] = posixpath.normpath(posixpath.join(posixpath.dirname(where), m.linkname))
                        if m.linkname.startswith("/"):
                            links[where] = posixpath.normpath(m.linkname.lstrip("/"))
                    elif m.islnk():
                        links[where] = posixpath.normpath(m.linkname)
            return files, links
    die("%s holds no data.tar" % path)


def needed(elf, what):
    """The DT_NEEDED names of a 64-bit little-endian ELF file."""
    if elf[:6] != b"\x7fELF\x02\x01":
        die("%s is no ELF64 file" % what)
    phoff, phentsize, phnum = struct.unpack_from("<Q", elf, 32)[0], *struct.unpack_from("<HH", elf, 54)
    segments = [struct.unpack_from("<IIQQQQ", elf, phoff + i * phentsize) for i in range(phnum)]
    at = lambda addr: next(o + addr - v for t, _, o, v, _, sz in segments if t == 1 and v <= addr < v + sz)
    names, strtab = [], None
    for t, _, off, _, _, size in segments:
        if t != 2:
            continue
        for i in range(off, off + size, 16):
            tag, value = struct.unpack_from("<qQ", elf, i)
            if tag == 0:
                break
            if tag == 1:
                names.append(value)
            elif tag == 5:
                strtab = at(value)
    return [elf[strtab + n:elf.index(b"\0", strtab + n)].decode() for n in names]


def collect(packages, triplet, base, cache, roots):
    """The files of the packages reached from `roots`: ({path: (package, bytes)}, resolve(path), {soname: path})."""
    files, links = {}, {}                           # path -> (package, bytes); path -> target
    for n in candidates(packages, roots):
        d = packages[n]
        deb = fetch("%s/%s" % (base, d["Filename"].replace("+", "%2b")), os.path.join(cache, d["SHA256"] + ".deb"),
                    d["SHA256"])
        f, l = deb_files(deb)
        files.update({p: (n, b) for p, b in f.items()})
        links.update(l)

    def resolve(path):
        for _ in range(8):
            if path in files:
                return path
            path = links.get(path, "")
        return None

    by_name = {}                                    # soname -> path of the real file
    # the usual folders first, then libraries kept in a folder of their own (pulseaudio, blas, lapack)
    usual = ("usr/lib/" + triplet, "usr/lib64", "lib64", "lib/" + triplet)
    order = lambda p: (usual.index(posixpath.dirname(p)) if posixpath.dirname(p) in usual else len(usual), p)
    for p in sorted(set(files) | set(links), key=order):
        name = posixpath.basename(p)
        if ".so" in name and p.startswith(("usr/lib", "lib")) and resolve(p):
            by_name.setdefault(name, resolve(p))
    return files, by_name


def follow(files, by_name, roots, skip_names=(), skip_packages=()):
    """{soname: path} of `roots` and everything DT_NEEDED reaches from them; what is skipped is not followed."""
    chosen, todo = {}, list(roots)
    while todo:
        name = todo.pop()
        if name in chosen or name in skip_names:
            continue
        if name not in by_name:
            die("no package of the closure holds %s" % name)
        if files[by_name[name]][0] in skip_packages:
            continue
        chosen[name] = by_name[name]
        todo += needed(files[chosen[name]][1], name)
    return chosen


def write(path, head, packages, files, chosen):
    """Write one list and say how large it is."""
    used = sorted({files[p][0] for p in chosen.values()})
    out = list(head)
    for n in used:
        d = packages[n]
        out.append("package %s %s %s %s %s" % (n, d["Version"], d["Size"], d["SHA256"], d["Filename"]))
    for name, where in sorted(chosen.items()):
        package, body = files[where]
        out.append("file %s %d %s %s %s" % (name, len(body), hashlib.sha256(body).hexdigest(), package, where))
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    print("%s: %d libraries from %d packages, %.1f MiB to download, %.1f MiB installed" % (
        path, len(chosen), len(used), sum(int(packages[n]["Size"]) for n in used) / 2**20,
        sum(len(files[p][1]) for p in chosen.values()) / 2**20))


def main():
    ap = argparse.ArgumentParser(add_help=False)
    for name in ("--snapshot", "--keyring", "--gstreamer", "-o"):
        ap.add_argument(name, required=True)
    ap.add_argument("--arch", choices=ARCHES, default="amd64")
    ap.add_argument("--cache")
    args = ap.parse_args()
    machine, triplet, loader = ARCHES[args.arch]
    cache = args.cache or tempfile.mkdtemp(prefix="codecs-list-")
    os.makedirs(cache, exist_ok=True)
    base = "https://snapshot.debian.org/archive/debian/" + args.snapshot
    version = lambda n: packages[n]["Version"].split(":")[-1]
    try:
        packages = index(base, args.arch, cache, args.keyring)
        files, by_name = collect(packages, triplet, base, cache, ROOT_PACKAGES)
        chosen = follow(files, by_name, list(ROOTS) + [loader])
        write(args.o, ["meoos-codecs 1", "version %s+%s" % (version("libavcodec63"), args.snapshot[:8]),
                       "arch " + machine, "snapshot " + args.snapshot, "glibc " + packages["libc6"]["Version"]],
              packages, files, chosen)

        files, by_name = collect(packages, triplet, base, cache, ROOT_PACKAGES + (PLUGIN_PACKAGE,))
        plugin = posixpath.join("usr/lib", triplet, "gstreamer-1.0", PLUGIN)
        if plugin not in files:
            die("%s holds no %s" % (PLUGIN_PACKAGE, plugin))
        by_name[PLUGIN] = plugin
        extra = follow(files, by_name, [PLUGIN], chosen, PROVIDED)
        write(args.gstreamer, ["meoos-codecs-gstreamer 1", "version gst%s" % version(PLUGIN_PACKAGE).split("-")[0],
                               "arch " + machine, "snapshot " + args.snapshot], packages, files, extra)
    finally:
        if not args.cache:
            shutil.rmtree(cache, ignore_errors=True)


if __name__ == "__main__":
    main()
