"""The structs the file system writes into a program's memory (struct vstat, struct vdirent).

A declaration that is smaller than the system's gets the program's stack overwritten: it crashes on return.
"""
import pathlib
import re
from c3test import *

ROOT = pathlib.Path(__file__).resolve().parents[2]
FILLERS = re.compile(r'\bfn\s+(vfs_stat|vfs_fstat|vfs_readdir)\b')


def test_structs_are_declared_once_in_rust(vm):
    found = sorted(str(path.relative_to(ROOT)) for path in (ROOT / 'rust').rglob('*.rs')
                   if 'target' not in path.parts and FILLERS.search(path.read_text()))
    check_eq(found, ['sdk/rust/meokit/src/fs.rs'], 'use meokit::fs instead of binding these functions again')


def test_ssh_keygen_finds_an_existing_key(vm):
    vm.out('rm -f /tmp/key /tmp/key.pub')
    vm.out('ssh-keygen -f /tmp/key', timeout=60)
    # the second run asks the file system about a file that exists, which is when the struct is filled
    st, out = vm.sh('ssh-keygen -f /tmp/key', timeout=60)
    check(st in (0, 1), 'status %s: %s' % (st, out))
    vm.out('rm -f /tmp/key /tmp/key.pub')
