"""Long paths and names (docs/system/filesystem.md, "Paths and names"): 1023 bytes of path, 255 of name, and an error
beyond that, never a shortened name."""
from c3test import *

TOP = '/root/long'
A, B, C = 'a' * 250, 'b' * 250, 'c' * 250
THREE = '%s/%s/%s/%s' % (TOP, A, B, C)                  # 763 bytes
FULL = '%s/%s/%s' % (THREE, 'd' * 250, 'f' * 8)         # 1023 bytes, the longest path
TOO_LONG = 'File name too long'


def test_longest_path(vm):
    check_eq(len(FULL), 1023)
    vm.out('mkdir -p %s' % FULL.rsplit('/', 1)[0], timeout=30)
    vm.out('echo deep > %s' % FULL, timeout=30)
    check_eq(vm.out('cat %s' % FULL, timeout=30), 'deep\n')
    # relative to a folder deep down
    vm.out('cd %s' % THREE, timeout=30)
    try:
        check_eq(vm.out('cat %s/%s' % ('d' * 250, 'f' * 8), timeout=30), 'deep\n')
    finally:
        vm.out('cd /root')


def test_one_byte_more_is_refused(vm):
    st, out = vm.sh('echo x > %sg' % FULL, timeout=30)
    check(st != 0, "a path of 1024 bytes was accepted")
    check_in(TOO_LONG, out, "error for a path of 1024 bytes")
    check_eq(vm.out('ls %s' % FULL.rsplit('/', 1)[0], timeout=30).split(), ['f' * 8], "nothing was made under a cut name")


def test_names(vm):
    vm.out('mkdir -p %s/n; echo n > %s/n/%s' % (TOP, TOP, 'n' * 255))
    check_eq(vm.out('ls %s/n' % TOP).split(), ['n' * 255])
    st, out = vm.sh('echo x > %s/n/%s' % (TOP, 'm' * 256))
    check(st != 0, "a name of 256 bytes was accepted")
    check_in(TOO_LONG, out, "error for a name of 256 bytes")


def test_copy_move_remove(vm):
    vm.out('cp -r %s/%s %s/copy' % (TOP, A, TOP), timeout=30)
    check_eq(vm.out('cat %s/copy/%s/%s/%s/%s' % (TOP, B, C, 'd' * 250, 'f' * 8), timeout=30), 'deep\n')
    vm.out('mv %s/copy %s/moved' % (TOP, TOP), timeout=30)
    vm.out('rm -r %s' % TOP, timeout=60)
    check(vm.sh('ls %s' % TOP)[0] != 0, "rm -r left a long tree behind")


def test_remove_a_very_deep_tree(vm):
    # some 500 folders, one in the other: rm -r must not need stack for each
    deep = TOP + '/x' * 500
    vm.out('mkdir -p %s' % deep, timeout=120)
    vm.out('rm -r %s' % TOP, timeout=120)
    check(vm.sh('ls %s' % TOP)[0] != 0, "rm -r left a deep tree behind")


test_remove_a_very_deep_tree.timeout = 300
