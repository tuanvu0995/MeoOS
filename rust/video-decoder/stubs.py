#!/usr/bin/env python3
"""Make empty shared libraries with the names, symbols and symbol versions of stubs.txt, for the linker only.

    stubs.py stubs.txt <out dir> <cross prefix>      writes <out dir>/<soname> for every library of the list"""
import os
import subprocess
import sys


def main():
    listed, out, cross = sys.argv[1:]
    libraries = {}
    with open(listed) as file:
        for line in file:
            if line.strip() and not line.startswith('#'):
                soname, version, name = line.split()
                libraries.setdefault(soname, {}).setdefault(version, []).append(name)
    os.makedirs(out, exist_ok=True)
    for soname, versions in libraries.items():
        base = os.path.join(out, soname)
        names = [name for group in versions.values() for name in group]
        with open(base + '.s', 'w') as file:
            file.write('.text\n' + ''.join(f'.globl {n}\n.type {n}, @function\n{n}: ret\n' for n in names))
        with open(base + '.map', 'w') as file:
            for version, group in sorted(versions.items()):
                file.write(f'{version} {{ global: {" ".join(n + ";" for n in group)} }};\n')
        subprocess.run([cross + 'as', '-o', base + '.o', base + '.s'], check=True)
        subprocess.run([cross + 'ld', '-shared', '-soname', soname, '--version-script', base + '.map',
                        '-o', base, base + '.o'], check=True)


if __name__ == '__main__':
    main()
