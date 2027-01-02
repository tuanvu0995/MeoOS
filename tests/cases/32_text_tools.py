"""The small commands of the shtools program (docs/system/text-tools.md) and the shell's timeout."""
import time
from c3test import *


def test_diff_and_patch(vm):
    vm.out('mkdir -p /tmp/t; cd /tmp/t; seq 1 9 > a; seq 1 9 > b; echo ten >> b')
    check_eq(vm.sh('diff -u a b > p')[0], 1, "files that differ")
    check_eq(vm.sh('cmp -s a b')[0], 1, "cmp of different files")
    vm.out('patch a p')
    check_eq(vm.sh('cmp a b')[0], 0, "patched file")
    check_eq(vm.sh('diff a b')[0], 0, "no difference left")
    check_eq(vm.sh('patch a p')[0], 1, "a patch that is applied already does not fit")


def test_expr_and_digests(vm):
    check_eq(vm.out('expr 6 \\* 7'), '42\n')
    check_eq(vm.sh('expr 1 - 1')[0], 1, "status for 0")
    check_eq(vm.out('echo -n abc | md5sum'), '900150983cd24fb0d6963f7d28e17f72  -\n')
    check_in('ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad', vm.out('echo -n abc | sha256sum'))
    check_eq(vm.out('echo hello | base64 | base64 -d'), 'hello\n')


def test_mktemp_is_private(vm):
    name = vm.out('mktemp').strip()
    check_in('-rw-------', vm.out('ls -l %s' % name), "mode of a new temporary file")
    folder = vm.out('mktemp -d').strip()
    check_in('drwx------', vm.out('ls -la %s' % folder), "mode of a new temporary folder")
    check_eq(vm.out('cd /tmp; realpath ./t/../t'), '/tmp/t\n')
    vm.out('rm -r %s %s' % (name, folder))


def test_pgrep_and_pkill(vm):
    vm.sh('burn 60 &')
    wait_for(lambda: vm.sh('pgrep -x burn')[0] == 0, 5, what="pgrep to see burn")
    vm.out('pkill -x burn')
    wait_for(lambda: vm.sh('pgrep -x burn')[0] == 1, 5, what="burn to end")


def test_timeout(vm):
    t0 = time.time()
    check_eq(vm.sh('timeout 1 sleep 30', timeout=20)[0], 124, "a command that was too slow")
    check(time.time() - t0 < 15, "timeout took %.1f s" % (time.time() - t0))
    check_eq(vm.out('timeout 5 echo quick'), 'quick\n')
    check_eq(vm.sh('timeout 5 false')[0], 1, "the status of the command")
    check_eq(vm.out('echo piped | timeout 5 cat'), 'piped\n')
