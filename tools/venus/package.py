#!/usr/bin/env python3
"""Make the package meo-vulkan and the Vulkan sample programs as app packages (docs/graphics/vulkan-package.md). ARM64 with Mesa's Venus, amd64 with its Intel driver ANV.

    tools/venus/package.py --tree <tree> --sysroot <dir> --keys <build>/keys --out <dir>
    tools/venus/package.py --arch x86_64 --tree <tree> --keys <build>/keys --out <dir>

For amd64 the tree is the one tools/anv/build.sh made: it holds the libraries and the programs, built already, and
the package gets meo-vulkan.c3pkg, vktest.c3pkg, tri.c3pkg, wsitest.c3pkg, vkcompute.c3pkg and drmtest.c3pkg.

--tree     the files of a disk that tools/venus/build.sh made (Mesa's Venus driver and the libraries): read only
--sysroot  the ARM64 glibc sysroot that tree was built with, the folder that holds usr/ and lib/: read only
--keys     the TEST keys of a build: meo-vulkan is signed with pkg-test-vendor.key, the programs with pkg-test.key
--out      gets meo-vulkan.c3pkg, vktest.c3pkg, tri.c3pkg, wsitest.c3pkg, drmtest.c3pkg, vk-triangle.c3pkg and, to test the refusal,
           third-party/meo-vulkan.c3pkg (the same library signed with pkg-test.key), newer/meo-vulkan.c3pkg
           (version 1.2.0) and abi2/meo-vulkan.c3pkg (another ABI), to test updates

Mesa is not built here. libdrm (sdk/tools/libdrm) and the programs are built from this source tree with clang,
rust-lld and cargo (target aarch64-unknown-none), which run on macOS and on Linux. The same inputs and tools
give the same files, byte for byte."""
import argparse, hashlib, io, json, os, shutil, subprocess, sys, contextlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg  # noqa: E402

TRIPLE = "aarch64-linux-gnu"
INSTALLED = "/data/apps/meo-vulkan"         # where the installer puts the library, and what programs are linked to
LOADER = "ld-linux-aarch64.so.1"
# from the tree, unmodified: file name -> what it is, for the notice
LIBRARIES = {
    LOADER: "glibc", "libc.so.6": "glibc", "libm.so.6": "glibc",
    "libvulkan.so.1": "Vulkan-Loader", "libvulkan_virtio.so": "Mesa",
    "libz.so.1": "zlib", "libzstd.so.1": "zstd",
}
# our window-system layer (wsi.c) and how the loader is told about it
WSI = "libVkLayer_meoos_wsi.so"
WSI_MANIFEST = {"file_format_version": "1.2.0", "layer": {
    "name": "VK_LAYER_MEOOS_wsi", "type": "GLOBAL", "library_path": INSTALLED + "/lib/" + WSI,
    "api_version": "1.4.0", "implementation_version": "1", "description": "Windows of MeoOS for Vulkan",
    "instance_extensions": [{"name": n, "spec_version": v} for n, v in
                            (("VK_KHR_surface", "25"), ("VK_EXT_headless_surface", "1"), ("VK_MEOOS_surface", "1"))],
    "device_extensions": [{"name": "VK_KHR_swapchain", "spec_version": "70", "entrypoints": []},
                          {"name": "VK_KHR_incremental_present", "spec_version": "2", "entrypoints": []}],
    "disable_environment": {"MEOOS_DISABLE_WSI": "1"}}}
# The exact versions of what is shipped. The first is checked against the library itself.
GLIBC = "Debian GLIBC 2.44-6"
LIBDRM = os.path.join(ROOT, "sdk/third_party/libdrm")
LIBDRM_NOTICE = """libdrm 2.4.125 (libdrm.so.2), built for MeoOS
    Upstream's files are unmodified; how it finds the device is replaced (sdk/tools/libdrm/libdrm.c of MeoOS, MIT).
    The notices of its authors, and the licence (MIT): libdrm.txt
"""
NOTICE = """meo-vulkan: what this package ships

glibc 2.44, Debian package version 2.44-6 (%(glibc)s), unmodified
    Copyright (C) Free Software Foundation, Inc. and others.
    GNU Lesser General Public License, version 2.1 or later: LGPL-2.1.txt
    The dynamic loader, libc and libm are used as shared libraries. A modified version with the same interface may
    be put in their place. The source is Debian's source package glibc 2.44-6.
Mesa 26.3.2 (Venus, the Vulkan driver for virtio-gpu), unmodified
    Copyright (C) the Mesa authors. MIT, with some files under other permissive licences: MIT.txt
venus-protocol 1.1.3 (built into Venus)
    Copyright (C) Google LLC and the venus-protocol authors. MIT: MIT.txt
Khronos Vulkan-Loader 1.4.363, unmodified
    Copyright (C) The Khronos Group Inc., Valve Corporation, LunarG, Inc. Apache License 2.0: Apache-2.0.txt
zlib 1.3.2, unmodified
    zlib License: zlib.txt
Zstandard 1.6.0, unmodified
    BSD 3-Clause License (chosen of its two): BSD-3-Clause-zstd.txt
libVkLayer_meoos_wsi.so
    The window-system layer of MeoOS (tools/venus/wsi.c), MIT: MIT.txt. It is built with the Vulkan headers
    (Apache-2.0 OR MIT).
%(libdrm)s
Files of this build (SHA-256):
"""


LIBDRM_INCLUDES = ("-I" + LIBDRM, "-I" + os.path.join(LIBDRM, "include/drm"))


def run(*args, **kw):
    subprocess.run(list(args), check=True, **kw)


def find_lld():
    sysroot = subprocess.check_output(["rustc", "--print", "sysroot"], text=True).strip()
    host = next(l.split()[1] for l in subprocess.check_output(["rustc", "-vV"], text=True).splitlines()
                if l.startswith("host:"))
    return os.path.join(sysroot, "lib", "rustlib", host, "bin", "rust-lld")


def use_rustup():
    """rustup's toolchain before any other, as the Makefile does: it has the target and rust-lld."""
    os.environ["PATH"] = os.path.expanduser("~/.cargo/bin") + os.pathsep + os.environ.get("PATH", "")


class Cross:
    """Compile with clang and link with rust-lld against the sysroot."""

    def __init__(self, sysroot, work):
        self.sys, self.work, self.lld = sysroot, work, find_lld()
        self.lib = os.path.join(sysroot, "usr", "lib", TRIPLE)
        os.makedirs(work, exist_ok=True)

    def compile(self, source, name, *flags):
        out = os.path.join(self.work, name + ".o")
        run("clang", "--target=" + TRIPLE, "--sysroot=" + self.sys, "-isystem", os.path.join(self.sys, "usr/include"),
            "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-missing-field-initializers",
            "-mno-outline-atomics", "-ffunction-sections", "-fdata-sections", *flags, "-c", source, "-o", out)
        return out

    def link(self, out, *args):
        run(self.lld, "-flavor", "gnu", "--sysroot=" + self.sys, "-L", self.lib, "-L",
            os.path.join(self.sys, "lib", TRIPLE), "--hash-style=gnu", "--build-id=none", "--gc-sections",
            "--strip-all", "-o", out, *args)

    def program(self, out, objects, libs=()):
        """An app.elf: not position independent and at 4 GB, where ARM64 MeoOS loads programs; its loader and
        libraries are those of the installed package."""
        self.link(out, "--image-base=0x100000000", "--dynamic-linker=%s/lib/%s" % (INSTALLED, LOADER),
                  "--disable-new-dtags", "-rpath", INSTALLED + "/lib",
                  os.path.join(self.lib, "crt1.o"), os.path.join(self.lib, "crti.o"), *objects,
                  "-lvulkan", *libs, "-lc", os.path.join(self.lib, "crtn.o"))

    def shared(self, out, soname, objects, *flags):
        self.link(out, "-shared", "-soname", soname, *flags, *objects, "-lc")


def package(out, key, conf, elf=None, files=None, arch="aarch64"):
    """Build one package the way "c3pkg.py build" does, from a package.conf text or file."""
    args = ["--key", key, "--conf", conf, "-o", out, "--arch", arch]
    args += ["--elf", elf] if elf else []
    args += ["--files", files] if files else []
    said = io.StringIO()
    with contextlib.redirect_stdout(said):
        c3pkg.cmd_build(args)
    print(said.getvalue().strip())


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    return path


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def library_files(tree, cross, stage):
    """The files of meo-vulkan below `stage`."""
    lib = os.path.join(stage, "lib")
    os.makedirs(lib)
    for name in LIBRARIES:
        source = os.path.join(tree, "lib" if name == LOADER else os.path.join("usr/lib", TRIPLE), name)
        shutil.copyfile(source, os.path.join(lib, name))
    with open(os.path.join(lib, "libc.so.6"), "rb") as f:
        if GLIBC.encode() not in f.read():
            sys.exit("package.py: the tree's glibc is not %s: correct GLIBC and NOTICE" % GLIBC)
    source = os.path.join(ROOT, "sdk/tools/libdrm")         # as sdk/tools/libdrm/build.sh does it with gcc
    drm = cross.compile(os.path.join(source, "libdrm.c"), "libdrm", "-fPIC", *LIBDRM_INCLUDES,
                        "-fno-semantic-interposition", "-Wno-unused-function", "-Wno-unused-but-set-variable")
    cross.shared(os.path.join(lib, "libdrm.so.2"), "libdrm.so.2", [drm], "-Bsymbolic", "-z", "now",
                 "--version-script=" + os.path.join(source, "libdrm.map"))
    wsi = cross.compile(os.path.join(HERE, "wsi.c"), "wsi", "-fPIC", "-fvisibility=hidden",
                        "-I" + os.path.join(ROOT, "sdk/include"), "-I" + os.path.join(ROOT, "include"), "-I" + HERE, "-I" + os.path.join(ROOT, "sdk/tools/venus"))
    cross.shared(os.path.join(lib, WSI), WSI, [wsi])
    write(os.path.join(stage, "share/vulkan/implicit_layer.d/meoos_wsi.json"), json.dumps(WSI_MANIFEST) + "\n")
    write(os.path.join(stage, "share/vulkan/icd.d/virtio_icd.json"),
          '{"file_format_version":"1.0.1","ICD":{"library_path":"%s/lib/libvulkan_virtio.so",'
          '"api_version":"1.4.0"}}\n' % INSTALLED)
    licences = os.path.join(stage, "share/licenses")
    os.makedirs(licences)
    for name in os.listdir(os.path.join(HERE, "licenses")):
        shutil.copyfile(os.path.join(HERE, "licenses", name), os.path.join(licences, name))
    shutil.copyfile(os.path.join(ROOT, "LICENSE"), os.path.join(licences, "AGPL-3.0.txt"))
    shutil.copyfile(os.path.join(ROOT, "senfs/LICENSE"), os.path.join(licences, "LGPL-2.1.txt"))
    shutil.copyfile(os.path.join(LIBDRM, "LICENSE"), os.path.join(licences, "libdrm.txt"))
    names = sorted(os.listdir(lib))
    write(os.path.join(licences, "NOTICE.txt"), NOTICE % {"glibc": GLIBC, "libdrm": LIBDRM_NOTICE} +
          "".join("    %s  lib/%s\n" % (sha256(os.path.join(lib, n)), n) for n in names))


def rust_triangle(cross, out, licences):
    """vk-triangle: its Rust library by cargo and the C layer of meovk by clang, linked together. Returns the
    folder with the package's other files."""
    app = os.path.join(ROOT, "rust/pkg-samples/vk-triangle")
    target = os.path.join(cross.work, "cargo")
    # the paths of this machine stay out of the program
    home = os.environ.get("CARGO_HOME", os.path.expanduser("~/.cargo"))
    env = dict(os.environ, CARGO_TARGET_DIR=target,
               RUSTFLAGS="--remap-path-prefix=%s=. --remap-path-prefix=%s=cargo" % (ROOT, home))
    run("cargo", "build", "--quiet", "--release", "--locked", "--target", "aarch64-unknown-none",
        "--manifest-path", os.path.join(app, "Cargo.toml"), env=env)
    glue = cross.compile(os.path.join(ROOT, "sdk/rust/meovk/glibc.c"), "glibc", "-I" + os.path.join(ROOT, "sdk/include"), "-I" + os.path.join(ROOT, "include"),
                         "-I" + HERE, "-I" + os.path.join(ROOT, "sdk/tools/venus"))
    cross.program(out, [os.path.join(target, "aarch64-unknown-none/release/libvk_triangle.a"), glue])
    # ash is compiled into the program: its licence goes with it
    said = subprocess.check_output(["cargo", "metadata", "--format-version", "1", "--locked", "--manifest-path",
                                    os.path.join(app, "Cargo.toml")], env=env)
    crate = next(p for p in json.loads(said)["packages"] if p["name"] == "ash")
    shutil.rmtree(licences, ignore_errors=True)
    os.makedirs(os.path.join(licences, "share/licenses"))
    shutil.copyfile(os.path.join(os.path.dirname(crate["manifest_path"]), "LICENSE-MIT"),
                    os.path.join(licences, "share/licenses/ash-LICENSE-MIT.txt"))


AMD64_NOTICE = """meo-vulkan for amd64: what this package ships

Mesa 26.3.2 (ANV, the Vulkan driver for Intel GPUs), unmodified
    Copyright (C) the Mesa authors. MIT, with some files under other permissive licences: MIT.txt
%(libdrm)slibVkLayer_meoos_wsi.so
    The window-system layer of MeoOS (tools/venus/wsi.c), MIT: MIT.txt
glibc, libstdc++, libgcc, zlib, Zstandard and the Khronos Vulkan-Loader, unmodified, from Debian
    The versions are in VERSIONS.txt and each one's copyright and licence in the file of its package's name. The
    sources are Debian's source packages of those versions.

Files of this build (SHA-256):
"""
AMD64_LIBRARIES = ("ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6", "libstdc++.so.6", "libgcc_s.so.1", "libz.so.1",
                   "libzstd.so.1", "libvulkan.so.1", "libvulkan_intel.so", "libdrm.so.2", WSI)


def amd64(tree, keys, out):
    """meo-vulkan with ANV, and the C test programs, from the tree of tools/anv/build.sh."""
    vendor, third = (os.path.join(keys, k) for k in ("pkg-test-vendor.key", "pkg-test.key"))
    work = os.path.join(out, "work")
    shutil.rmtree(work, ignore_errors=True)
    stage = os.path.join(work, "meo-vulkan")
    lib = os.path.join(stage, "lib")
    os.makedirs(lib)
    for name in AMD64_LIBRARIES:
        folder = "lib" if name.startswith("ld-linux") else "usr/lib/x86_64-linux-gnu"
        shutil.copyfile(os.path.join(tree, folder, name), os.path.join(lib, name))
    write(os.path.join(stage, "share/vulkan/icd.d/intel_icd.json"),
          '{"file_format_version":"1.0.1","ICD":{"library_path":"%s/lib/libvulkan_intel.so",'
          '"api_version":"1.4.0"}}\n' % INSTALLED)
    write(os.path.join(stage, "share/vulkan/implicit_layer.d/meoos_wsi.json"), json.dumps(WSI_MANIFEST) + "\n")
    licences = os.path.join(stage, "share/licenses")
    shutil.copytree(os.path.join(tree, "licenses"), licences)
    shutil.copyfile(os.path.join(HERE, "licenses", "MIT.txt"), os.path.join(licences, "MIT.txt"))
    shutil.copyfile(os.path.join(LIBDRM, "LICENSE"), os.path.join(licences, "libdrm.txt"))
    write(os.path.join(licences, "NOTICE.txt"), AMD64_NOTICE % {"libdrm": LIBDRM_NOTICE} +
          "".join("    %s  lib/%s\n" % (sha256(os.path.join(lib, n)), n) for n in sorted(AMD64_LIBRARIES)))
    conf = write(os.path.join(work, "meo-vulkan.conf"),
                 "id = meo-vulkan\nname = Intel graphics\nversion = 1.1.1\nshared-library = yes\nabi = 1\n")
    # the GPU composer, which the kernel starts from here (include/compose_gate.h)
    os.makedirs(os.path.join(stage, "libexec"))
    shutil.copy2(os.path.join(tree, "data/composer/composer"), os.path.join(stage, "libexec/composer"))
    package(os.path.join(out, "meo-vulkan.c3pkg"), vendor, conf, files=stage, arch="x86_64")
    for name, title in (("vktest", "Vulkan Test"), ("tri", "Vulkan C Triangle"), ("wsitest", "Vulkan Window Test"),
                        ("vkcompute", "Vulkan Compute Test"), ("drmtest", "DRM Test")):
        conf = write(os.path.join(work, name + ".conf"), "id = %s\nname = %s\nversion = 1.0.0\n"
                     "permissions = gpu\ndepends = meo-vulkan:1\ncommand-line = yes\n" % (name, title))
        package(os.path.join(out, name + ".c3pkg"), third, conf,
                elf=os.path.join(tree, "data/apps", name, "app.elf"), arch="x86_64")
    triangle = os.path.join(tree, "data/apps/vk-triangle/app.elf")
    if os.path.exists(triangle):                # tools/anv/build.sh was given its Rust library
        conf = write(os.path.join(work, "vk-triangle.conf"), "id = vk-triangle\nname = Vulkan Triangle\n"
                     "version = 1.0.0\npermissions = gpu\ndepends = meo-vulkan:1\ncommand-line = yes\n")
        package(os.path.join(out, "vk-triangle.c3pkg"), third, conf, elf=triangle, arch="x86_64")


def main():
    use_rustup()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--arch", choices=("aarch64", "x86_64"), default="aarch64")
    for name in ("--tree", "--keys", "--out"):
        ap.add_argument(name, required=True)
    ap.add_argument("--sysroot", help="needed for aarch64")
    args = ap.parse_args()
    if args.arch == "x86_64":
        return amd64(os.path.abspath(args.tree), os.path.abspath(args.keys), os.path.abspath(args.out))
    if not args.sysroot:
        ap.error("--sysroot is needed for aarch64")
    tree, sysroot, out = (os.path.abspath(p) for p in (args.tree, args.sysroot, args.out))
    for p in (tree, sysroot):
        if os.path.commonpath([p, out]) == p:
            sys.exit("package.py: --out must not be inside %s, which is only read" % p)
    vendor, third = (os.path.join(args.keys, k) for k in ("pkg-test-vendor.key", "pkg-test.key"))
    work = os.path.join(out, "work")
    shutil.rmtree(work, ignore_errors=True)
    cross = Cross(sysroot, work)

    stage = os.path.join(work, "meo-vulkan")
    library_files(tree, cross, stage)
    # the GPU composer, which the kernel starts from here (include/compose_gate.h)
    os.makedirs(os.path.join(stage, "libexec"))
    cross.program(os.path.join(stage, "libexec/composer"),
                  [cross.compile(os.path.join(HERE, "composer.c"), "composer", "-I" + os.path.join(ROOT, "sdk/include"), "-I" + os.path.join(ROOT, "include"),
                                 "-I" + HERE, "-I" + os.path.join(ROOT, "sdk/tools/venus"))])
    conf = write(os.path.join(work, "meo-vulkan.conf"),
                 "id = meo-vulkan\nname = Intel graphics\nversion = 1.1.1\nshared-library = yes\nabi = 1\n")
    package(os.path.join(out, "meo-vulkan.c3pkg"), vendor, conf, files=stage)
    package(os.path.join(out, "third-party", "meo-vulkan.c3pkg"), third, conf, files=stage)
    # to test updates of the library: the same files as a newer version, and as another ABI
    for folder, version, abi in (("newer", "1.2.0", 1), ("abi2", "2.0.0", 2)):
        other = write(os.path.join(work, folder + ".conf"), "id = meo-vulkan\nname = Vulkan\nversion = %s\n"
                      "shared-library = yes\nabi = %d\n" % (version, abi))
        package(os.path.join(out, folder, "meo-vulkan.c3pkg"), vendor, other, files=stage)

    for name, title in (("vktest", "Vulkan Test"), ("tri", "Vulkan C Triangle"), ("wsitest", "Vulkan Window Test")):
        elf = os.path.join(work, name + ".elf")
        cross.program(elf, [cross.compile(os.path.join(HERE, name + ".c"), name, "-I" + os.path.join(ROOT, "sdk/include"), "-I" + os.path.join(ROOT, "include"))])
        conf = write(os.path.join(work, name + ".conf"), "id = %s\nname = %s\nversion = 1.0.0\n"
                     "permissions = gpu\ndepends = meo-vulkan:1\ncommand-line = yes\n" % (name, title))
        package(os.path.join(out, name + ".c3pkg"), third, conf, elf=elf)

    elf = os.path.join(work, "drmtest.elf")
    cross.program(elf, [cross.compile(os.path.join(ROOT, "sdk/tools/libdrm/drmtest.c"), "drmtest", *LIBDRM_INCLUDES),
                        os.path.join(stage, "lib/libdrm.so.2")])
    conf = write(os.path.join(work, "drmtest.conf"), "id = drmtest\nname = DRM Test\nversion = 1.0.0\n"
                 "permissions = gpu\ndepends = meo-vulkan:1\ncommand-line = yes\n")
    package(os.path.join(out, "drmtest.c3pkg"), third, conf, elf=elf)

    elf, licences = os.path.join(work, "vk-triangle.elf"), os.path.join(work, "vk-triangle")
    rust_triangle(cross, elf, licences)
    package(os.path.join(out, "vk-triangle.c3pkg"), third,
            os.path.join(ROOT, "rust/pkg-samples/vk-triangle/package.conf"), elf=elf, files=licences)


if __name__ == "__main__":
    main()
