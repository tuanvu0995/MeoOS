"""chown -R and chmod -R: whole trees, failures on the way, the depth limit, and what an ordinary user may do."""
import re
from c3test import *

T = '/tmp/tree'
FILES = 40                      # enough for a directory to change its layout on disk while it is walked


def _tree(vm, top):
    vm.out('rm -rf %s; mkdir -p %s/a/b %s/c' % (top, top, top))
    vm.out('i=0; while [ $i -lt %d ]; do i=$((i+1)); echo $i > %s/a/f$i; done' % (FILES, top), timeout=60)
    vm.out('echo deep > %s/a/b/deep; echo other > %s/c/other' % (top, top))


def _entries(vm, top):
    """{path: (mode, owner, group)} of the tree, top included"""
    found = {}
    for path in vm.out('find %s' % top).split():
        line = re.sub(r'\x1b\[[0-9;]*m', '', vm.out('ls -la %s' % path)).split('\n')   # names are coloured
        line = next(l for l in line if l and (l.split()[-1] in ('.', path, path.split('/')[-1])))
        part = line.split()
        found[path] = (part[0][1:], part[2], part[3])
    return found


def _as_bob(vm):
    mark = vm.mark()
    vm.send('su - bob\r')
    vm.expect(r'\$ ', 10, mark=mark, what="bob's prompt")


def _back(vm):
    mark = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=mark, what="root's prompt")


def test_chown_a_tree(vm):
    vm.out('useradd bob')
    _tree(vm, T)
    vm.out('chown -R bob %s' % T, timeout=60)
    owners = {v[1:] for v in _entries(vm, T).values()}
    check_eq(owners, {('bob', 'bob')}, "every entry of the tree")
    vm.out('chown -R root:bob %s/' % T, timeout=60)
    check_eq({v[1:] for v in _entries(vm, T).values()}, {('root', 'bob')}, "with a group, and a trailing slash")


test_chown_a_tree.timeout = 240


def test_chmod_a_tree_as_its_owner(vm):
    vm.out('chown -R bob %s' % T, timeout=60)
    _as_bob(vm)
    try:
        vm.out('chmod -R 600 %s' % T, timeout=60)           # takes away what the walk itself needs
        vm.out('chmod -R 750 %s' % T, timeout=60)           # and gives it back
    finally:
        _back(vm)
    check_eq({v[0] for v in _entries(vm, T).values()}, {'rwxr-x---'}, "every mode after 600 and then 750")


test_chmod_a_tree_as_its_owner.timeout = 240


def test_an_ordinary_user_is_refused(vm):
    _tree(vm, '/tmp/roots')
    vm.out('chmod 755 /tmp/roots')
    before = _entries(vm, '/tmp/roots')
    _as_bob(vm)
    try:
        status, out = vm.sh('chown -R bob /tmp/roots', timeout=60)
        check(status != 0 and 'denied' in out.lower(), "chown -R by an ordinary user: %d %r" % (status, out))
        status, out = vm.sh('chmod -R 777 /tmp/roots', timeout=60)
        check(status != 0, "chmod -R of another user's tree ended with status 0: %r" % out)
    finally:
        _back(vm)
    check_eq(_entries(vm, '/tmp/roots'), before, "root's tree after bob's attempts")


test_an_ordinary_user_is_refused.timeout = 240


def test_a_failure_does_not_stop_the_rest(vm):
    vm.out('chown -R bob %s; chmod -R 755 %s' % (T, T), timeout=90)
    vm.out('chown root %s/a/f7' % T)                        # one file that bob may not change
    _as_bob(vm)
    try:
        status, out = vm.sh('chmod -R 700 %s' % T, timeout=60)
    finally:
        _back(vm)
    check(status == 1, "status after one refused file: %d" % status)
    check(re.search(r'chmod: %s/a/f7: ' % T, out), "the refused file is named: %r" % out)
    entries = _entries(vm, T)
    check_eq(entries[T + '/a/f7'][0], 'rwxr-xr-x', "the refused file")
    check_eq({v[0] for p, v in entries.items() if p != T + '/a/f7'}, {'rwx------'}, "everything else")


test_a_failure_does_not_stop_the_rest.timeout = 240


def test_depth_limit_and_wrong_calls(vm):
    deep = '/tmp/d' + '/x' * 11
    vm.out('mkdir -p %s' % deep)
    status, out = vm.sh('chown -R bob /tmp/d')
    check(status == 1 and 'nested too deeply' in out, "a tree deeper than the limit: %d %r" % (status, out))
    check_in('bob', vm.out('ls -la /tmp/d/x'), "the levels above the limit are changed")
    check_eq(vm.sh('chown -R bob /')[0], 1, "/ is refused")
    check_eq(vm.sh('chmod -R 755 /tmp/nothing-here')[0], 1, "a path that does not exist")
    check_eq(vm.sh('chown -R bob')[0], 2, "no path")
    check_eq(vm.sh('chmod -R 9x /tmp/d')[0], 1, "a bad mode")


def test_an_ordinary_user_gives_a_file_to_no_other_group(vm):
    """By path and by descriptor (user/tests/linktest.c, "owners"); no links are needed, so this runs on littlefs too."""
    vm.sh('useradd bob')
    vm.out('echo x > /tmp/own; chown bob:root /tmp/own')
    _as_bob(vm)
    out = vm.sh('linktest owners /tmp/own')[1]
    _back(vm)
    check_in('linktest: 0 failed', out)
