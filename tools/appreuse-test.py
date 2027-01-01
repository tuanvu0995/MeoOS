#!/usr/bin/env python3
"""Host test of tools/appreuse.py on a small made-up checkout: what it accepts and what it refuses.

usage: python3 tools/appreuse-test.py       (needs no compiler and no QEMU)"""
import os
import subprocess
import sys
import tempfile

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'appreuse.py')
FILES = {
    'rust/app/src/main.rs': 'fn main() {}\n',
    'sdk/user/lib/start.c': '#include "shared.h"\n',
    'data/ca/roots': 'roots\n',
    'tools/apps.mk': '# rules\n',
    'tools/genapps.py': '# generator\n',
    'include/shared.h': '#define ABI 1\n',
    'include/kernel_only.h': '#define KERNEL 1\n',
    'third_party/lib/Cargo.toml': '[package]\n',
    'out/user/user/lib/start.c.o.d': 'out/user/user/lib/start.c.o: sdk/user/lib/start.c \\\n include/shared.h\ninclude/shared.h:\n',
    'out/sysimg/app.elf': 'program',
}
failures = []


def write(path, text):
    os.makedirs(os.path.dirname(path) or '.', exist_ok=True)
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text)


def tool(*args):
    return subprocess.run([sys.executable, TOOL, *args], capture_output=True, text=True)


def record():
    write('out/started', '')
    return tool('write', '--build', 'out', '--options', 'opts', '--newest', 'out/started', '--program', 'app')


def expect(title, accepted, says='', options='opts'):
    r = tool('check', '--from', 'out', '--to', 'to', '--options', options)
    good = (r.returncode == 0) == accepted and says in r.stderr + r.stdout
    print('%s  %s' % ('ok  ' if good else 'FAIL', title))
    if not good:
        failures.append(title)
        print(r.stdout + r.stderr)


def changed(title, path, text, accepted, says=''):
    """Check with one file changed or added, then put the tree back."""
    before = None
    if os.path.exists(path):
        with open(path, encoding='utf-8') as f:
            before = f.read()
    write(path, text)
    expect(title, accepted, says)
    if before is None:
        os.remove(path)
    else:
        write(path, before)


def main():
    with tempfile.TemporaryDirectory() as top:
        os.chdir(top)
        for path, text in FILES.items():
            write(path, text)
        expect('no record: refused', False, 'no apps.manifest')
        record()
        expect('unchanged tree: accepted', True, 'ok app')
        expect('other options: refused', False, 'build options differ', options='other')
        changed('program source changed', 'rust/app/src/main.rs', 'fn main() { }\n', False, 'main.rs')
        changed('header the programs include changed', 'include/shared.h', '#define ABI 2\n', False, 'shared.h')
        changed('header only the kernel includes changed', 'include/kernel_only.h', '#define KERNEL 2\n', True)
        changed('new file among the program sources', 'user/lib/new.c', '\n', False, 'added or removed')
        changed('program file replaced', 'out/sysimg/app.elf', 'other', False, 'not the program')
        os.utime('include/shared.h')
        expect('only the time of a source changed: accepted', True)
        os.utime('rust/app/src/main.rs', (2 ** 31, 2 ** 31))
        record()
        expect('source saved during the build: nothing recorded', False, 'no apps.manifest')
        os.chdir('/')
    print('%d failed' % len(failures))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
