#!/usr/bin/env python3
"""Host test of tools/sysapp.py: the kernel's list and the record it signs.

usage: python3 tools/sysapp-test.py       (needs no compiler and no QEMU)"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3sign                                                                              # noqa: E402
import c3update                                                                            # noqa: E402

TOOL = os.path.join(HERE, 'sysapp.py')
failures = []


def check(title, good, detail=''):
    print('%s  %s' % ('ok  ' if good else 'FAIL', title))
    if not good:
        failures.append(title)
        print(detail)


def tool(*args):
    return subprocess.run([sys.executable, TOOL, *args], capture_output=True, text=True)


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def write(path, data):
    with open(path, 'wb') as f:
        f.write(data)


def main():
    with tempfile.TemporaryDirectory() as top:
        os.chdir(top)
        write('list', b'# apps\neditor 1.2.3\nclock 1.0.0\n')
        r = tool('table', 'list', 'out.inc', 'on.h')
        check('table: versions as numbers, updates off', r.returncode == 0 and b'{ "editor", %du },' % (1 << 20 | 2 << 10 | 3)
              in read('out.inc') and read('on.h') == b'#define SYSAPP_UPDATES 0\n', r.stderr)
        r = tool('table', '--on', 'list', 'out.inc', 'on.h')
        check('table --on', r.returncode == 0 and read('on.h') == b'#define SYSAPP_UPDATES 1\n', r.stderr)
        for title, text in (('a program twice', b'a 1.0.0\na 1.0.1\n'), ('not a version', b'a 1.0\n'),
                            ('a part above 1023', b'a 1.2000.0\n')):
            write('bad', text)
            check('table refuses ' + title, tool('table', 'bad', 'x', 'y').returncode != 0)

        subprocess.run([sys.executable, os.path.join(HERE, 'c3update.py'), 'keygen-test', 'key'], check=True, capture_output=True)
        seed = c3update.load_seed('key')
        elf = b'\x7fELF' + os.urandom(9000)
        write('app', elf)
        common = ('sign', '--conf', 'list', '--key', 'key', '--arch', 'aarch64', '--id')
        r = tool(*common, 'editor', 'app', 'out')
        data = read('out/app.sys') if r.returncode == 0 else b''
        head = struct.Struct('<8sIIIIIIQ32sI20s')
        check('record: size is the header, three sums and the signature', len(data) == 96 + 3 * 32 + 64, r.stderr)
        if len(data) >= 96:
            magic, fmt, size, abi, version, arch, flags, length, ident, floor, reserved = head.unpack_from(data)
            check('record: header fields', head.size == 96 and magic == b'SENAPPS1' and (fmt, size, arch, flags) == (1, 96, 1, 0)
                  and abi >= 1 and version == (1 << 20 | 2 << 10 | 3) and length == len(elf) and floor == 0
                  and ident.rstrip(b'\0') == b'editor' and reserved == bytes(20))
            sums = b''.join(hashlib.sha256(elf[a:a + 4096].ljust(4096, b'\0')).digest() for a in range(0, len(elf), 4096))
            check('record: the page sums', data[96:-64] == sums)
            check('record: signed over header and sums', data[-64:] == c3sign.sign(
                seed, b'c3os-system-app\0' + hashlib.sha256(data[:-64]).digest()))
            check('app.elf is the program', read('out/app.elf') == elf)
        r = tool(*common, 'editor', '--version', '2.0.0', '--floor', '1.5.0', 'app', 'out2')
        data = read('out2/app.sys') if r.returncode == 0 else bytes(96)
        check('--version and --floor go into the record', head.unpack_from(data)[4] == 2 << 20
              and head.unpack_from(data)[9] == (1 << 20 | 5 << 10), r.stderr)
        check('a floor above the version is refused', tool(*common, 'editor', '--floor', '9.0.0', 'app', 'o').returncode != 0)
        check('a program that is not in the list is refused', tool(*common, 'desktop', 'app', 'o').returncode != 0)
        write('text', b'not a program')
        check('a file that is not a program is refused', tool(*common, 'editor', 'text', 'o').returncode != 0)
        os.chdir('/')
    print('%d failed' % len(failures))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
