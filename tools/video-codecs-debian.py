#!/usr/bin/env python3
"""Debian's FFmpeg for the tests of the codec add-on (docs/apps/video.md, "The codec add-on"). Nothing it downloads is
committed or goes into an image that is handed out: it is Debian's software, with its own licences and patents.

    video-codecs-debian.py libs <dir>      FFmpeg's libraries and all they load, as the add-on lays them out on a
                                           disk: <dir>/tree/data/codecs/ffmpeg63/
    video-codecs-debian.py tools <dir>     the same with the ffmpeg program, to make test clips: <dir>/root
    video-codecs-debian.py headers <dir>   FFmpeg's headers: <dir>/root/usr/include
    video-codecs-debian.py clips <dir>     test films made with Debian's ffmpeg (after `tools`): <dir>/clips

Everything comes from one snapshot of Debian forky for amd64. The signature of its InRelease is checked with Debian's
keyring and every file against the checksum of the signed index. Needs Linux with python3, gpgv, ar, tar and xz."""
import hashlib
import lzma
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.request

SNAPSHOT = 'https://snapshot.debian.org/archive/debian/20261225T000000Z/'
SUITE = 'forky'
ARCH = 'amd64'
KEYRING = '/usr/share/keyrings/debian-archive-keyring.gpg'
FFMPEG = '7:9.1-3'
GLIBC = '2.44-6'
ROOTS = ['libavcodec63', 'libavutil61', 'libswresample7', 'libc6']
# Packaging machinery: nothing loads it.
NEVER = {'debconf', 'dpkg', 'perl', 'perl-base'}
LOADER = 'ld-linux-x86-64.so.2'
MULTIARCH = 'x86_64-linux-gnu'


def fetch(url, sha256=None):
    with urllib.request.urlopen(url, timeout=120) as answer:
        data = answer.read()
    if sha256 and hashlib.sha256(data).hexdigest() != sha256:
        sys.exit(f'{url}: the checksum is wrong')
    return data


def index(work):
    """name -> fields, and virtual name -> packages that provide it, from a signed index."""
    signed = os.path.join(work, 'InRelease')
    with open(signed, 'wb') as file:
        file.write(fetch(f'{SNAPSHOT}dists/{SUITE}/InRelease'))
    release = os.path.join(work, 'Release')
    subprocess.run(['gpgv', '--keyring', KEYRING, '--output', release, signed], check=True)
    path = f'main/binary-{ARCH}/Packages.xz'
    with open(release) as file:
        listed = re.search(r'^SHA256:\n((?: .*\n)+)', file.read(), re.M).group(1)
    wanted = re.search(r'^ ([0-9a-f]{64})\s+\d+\s+' + re.escape(path) + '$', listed, re.M).group(1)
    packages, provides = {}, {}
    for block in lzma.decompress(fetch(f'{SNAPSHOT}dists/{SUITE}/{path}', wanted)).decode().split('\n\n'):
        fields = dict(line.split(': ', 1) for line in block.split('\n') if ': ' in line and not line.startswith(' '))
        if 'Package' in fields:
            packages[fields['Package']] = fields
            for item in fields.get('Provides', '').split(','):
                if item.strip():
                    provides.setdefault(item.split()[0], []).append(fields['Package'])
    for name, version in (('libavcodec63', FFMPEG), ('libc6', GLIBC)):
        if packages[name]['Version'] != version:
            sys.exit(f'{name} is {packages[name]["Version"]} in this snapshot, not {version}')
    return packages, provides


def closure(packages, provides, roots):
    seen, todo = set(), list(roots)
    while todo:
        name = todo.pop()
        if name in seen or name in NEVER:
            continue
        seen.add(name)
        fields = packages[name]
        for group in (fields.get('Pre-Depends', '') + ',' + fields.get('Depends', '')).split(','):
            if group.strip():
                first = group.split('|')[0].split()[0].split(':')[0]
                if first not in packages:
                    first = provides.get(first, [None])[0]
                if first:
                    todo.append(first)
    return sorted(seen)


def unpack(packages, names, directory):
    debs, root = os.path.join(directory, 'debs'), os.path.join(directory, 'root')
    os.makedirs(debs, exist_ok=True)
    os.makedirs(os.path.join(root, 'usr'), exist_ok=True)
    for link in ('lib', 'lib64', 'bin', 'sbin'):
        os.makedirs(os.path.join(root, 'usr', link), exist_ok=True)
        if not os.path.lexists(os.path.join(root, link)):
            os.symlink('usr/' + link, os.path.join(root, link))
    for name in names:
        fields = packages[name]
        deb = os.path.join(debs, fields['Filename'].rsplit('/', 1)[1])
        if not os.path.exists(deb):
            data = fetch(SNAPSHOT + fields['Filename'], fields['SHA256'])
            with open(deb + '.part', 'wb') as file:
                file.write(data)
            os.rename(deb + '.part', deb)
        member = next(m for m in subprocess.check_output(['ar', 't', deb], text=True).split() if m.startswith('data.tar'))
        ar = subprocess.Popen(['ar', 'p', deb, member], stdout=subprocess.PIPE)
        subprocess.run(['tar', '-x', '--keep-directory-symlink', '-' + {'xz': 'J', 'zst': '-zstd', 'gz': 'z'}
                        [member.rsplit('.', 1)[1]], '-C', root], stdin=ar.stdout, check=True)
        if ar.wait():
            sys.exit(f'{name}: cannot read the package')
    return root


def needed(path):
    """The DT_NEEDED names of a 64-bit little-endian ELF file."""
    with open(path, 'rb') as file:
        data = file.read()
    phoff, = struct.unpack_from('<Q', data, 32)
    phentsize, phnum = struct.unpack_from('<HH', data, 54)
    loads, dynamic = [], None
    for i in range(phnum):
        kind, _, offset, address, _, size = struct.unpack_from('<IIQQQQ', data, phoff + i * phentsize)
        if kind == 1:
            loads.append((address, offset, size))
        elif kind == 2:
            dynamic = (offset, size)
    if not dynamic:
        return []
    entries = [struct.unpack_from('<qQ', data, dynamic[0] + at) for at in range(0, dynamic[1], 16)]
    strtab = next(value for tag, value in entries if tag == 5)
    base = next(offset + strtab - address for address, offset, size in loads if address <= strtab < address + size)
    return [data[base + value:data.index(b'\0', base + value)].decode() for tag, value in entries if tag == 1]


def find(root, name):
    for folder in (f'usr/lib/{MULTIARCH}', 'usr/lib'):
        path = os.path.join(root, folder, name)
        if os.path.exists(path):
            return path
    # a few packages keep private libraries in a folder of their own, named by a RUNPATH
    for folder, _, files in os.walk(os.path.join(root, 'usr/lib', MULTIARCH)):
        if name in files:
            return os.path.join(folder, name)
    sys.exit(f'{name}: not in the packages')


def layout(root, out):
    """The flat folder of the add-on: FFmpeg's three libraries, what they load, and the loader."""
    lib = os.path.join(out, 'lib')
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(lib)
    todo, seen = ['libavcodec.so.63', 'libavutil.so.61', 'libswresample.so.7', LOADER], set()
    while todo:
        name = todo.pop()
        if name in seen:
            continue
        seen.add(name)
        source = find(root, name)
        shutil.copyfile(source, os.path.join(lib, name))
        os.chmod(os.path.join(lib, name), 0o755)
        todo += needed(source)
    with open(os.path.join(out, 'version'), 'w') as file:
        file.write(f'{FFMPEG} {SNAPSHOT.rstrip("/").rsplit("/", 1)[1]}\n')
    size = sum(os.path.getsize(os.path.join(lib, name)) for name in seen)
    print(f'{len(seen)} files, {size >> 20} MiB in {lib}')


# name -> (picture encoder options or None, sound encoder, seconds)
H264 = ['-c:v', 'libx264', '-preset', 'veryfast', '-bf', '3', '-pix_fmt', 'yuv420p']
H265 = ['-c:v', 'libx265', '-preset', 'veryfast', '-x265-params', 'bframes=3:log-level=error', '-tag:v', 'hvc1']
AAC = ['-c:a', 'aac', '-b:a', '128k']
CLIPS = {
    'h264-aac.mp4': H264 + AAC,
    'h264-aac.mkv': H264 + AAC,
    'h265-aac.mp4': H265 + ['-pix_fmt', 'yuv420p'] + AAC,
    'h265-10bit-aac.mkv': H265 + ['-pix_fmt', 'yuv420p10le'] + AAC,
    'h264-opus.mkv': H264 + ['-c:a', 'libopus'],
    'av1-aac.mp4': ['-c:v', 'libsvtav1', '-preset', '10', '-pix_fmt', 'yuv420p'] + AAC,
    'h264-444.mp4': ['-c:v', 'libx264', '-preset', 'veryfast', '-pix_fmt', 'yuv444p'] + AAC,
}


def clips(directory):
    """640x360, 30 pictures a second, 12 seconds, a moving pattern and a tone; and a damaged copy of the first of
    each codec (bytes changed in the middle third, the header and the index left whole)."""
    root, out = os.path.join(directory, 'root'), os.path.join(directory, 'clips')
    libraries = os.path.join(root, 'usr/lib', MULTIARCH)
    path = ':'.join([libraries] + sorted({os.path.join(libraries, d) for d in ('blas', 'lapack', 'pulseaudio')}))
    ffmpeg = [os.path.join(root, 'usr/lib', MULTIARCH, LOADER), '--library-path', path,
              os.path.join(root, 'usr/bin/ffmpeg'), '-nostdin', '-v', 'error', '-y']
    os.makedirs(out, exist_ok=True)
    source = ['-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=30', '-f', 'lavfi', '-i',
              'sine=frequency=440:sample_rate=48000', '-t', '12', '-ac', '2']
    for name, options in CLIPS.items():
        subprocess.run(ffmpeg + source + options + [os.path.join(out, name)], check=True)
    for name in ('h264-aac.mp4', 'h265-aac.mp4', 'av1-aac.mp4'):
        with open(os.path.join(out, name), 'rb') as file:
            data = bytearray(file.read())
        for at in range(len(data) // 3, len(data) * 2 // 3, 997):
            data[at] ^= 0x5A
        with open(os.path.join(out, 'damaged-' + name), 'wb') as file:
            file.write(data)
    print(f'{len(os.listdir(out))} clips in {out}')


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in ('libs', 'tools', 'headers', 'clips'):
        sys.exit(__doc__)
    what, directory = sys.argv[1], os.path.abspath(sys.argv[2])
    os.makedirs(directory, exist_ok=True)
    if what == 'clips':
        clips(directory)
        return
    packages, provides = index(directory)
    if what == 'headers':
        unpack(packages, ['libavcodec-dev', 'libavutil-dev'], directory)
        return
    roots = ROOTS + (['ffmpeg'] if what == 'tools' else [])
    root = unpack(packages, closure(packages, provides, roots), directory)
    if what == 'libs':
        layout(root, os.path.join(directory, 'tree/data/codecs/ffmpeg63'))


if __name__ == '__main__':
    main()
