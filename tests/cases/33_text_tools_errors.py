"""Error cases and the remaining commands of shtools (docs/system/text-tools.md)."""
from c3test import *


def test_errors(vm):
    vm.out('echo a > /tmp/e1')
    check_eq(vm.sh('cmp /tmp/e1 /tmp/none')[0], 2, "cmp of a missing file")
    check_eq(vm.sh('diff /tmp/e1 /tmp/none')[0], 2, "diff of a missing file")
    check_eq(vm.sh('patch /tmp/e1 /tmp/none')[0], 2, "a missing patch")
    check_eq(vm.sh('expr 1 +')[0], 2, "a wrong expression")
    check_eq(vm.sh('expr 1 / 0')[0], 2, "division by zero")
    check_eq(vm.sh('md5sum /tmp/none')[0], 1)
    check_eq(vm.sh('echo "!!!" | base64 -d')[0], 1, "not base64")
    check_eq(vm.sh('readlink /tmp/e1')[0], 1, "not a symbolic link")
    check_eq(vm.sh('realpath -e /tmp/none')[0], 1)
    check_eq(vm.sh('mktemp /tmp/noX')[0], 1, "a template without Xs")
    check_eq(vm.sh('pgrep -x no-such-task')[0], 1)
    check_eq(vm.sh('timeout soon true')[0] != 0, True)


def test_more_results(vm):
    vm.out('cd /tmp; echo one > m1; sha256sum m1 > sums')
    check_eq(vm.out('cd /tmp; sha256sum -c sums'), 'm1: OK\n')
    vm.out('echo two > /tmp/m1')
    check_eq(vm.sh('cd /tmp; sha256sum -c sums')[0], 1, "a changed file")
    check_eq(vm.out('readlink -f /tmp/../tmp/m1'), '/tmp/m1\n')
    check_eq(vm.out('expr abc : "a\\(.\\)"'), 'b\n')
    check_eq(vm.out('base64 /tmp/m1'), 'dHdvCg==\n')


def test_new_files_have_the_usual_mode(vm):
    vm.out('echo x > /tmp/plain; cp /tmp/plain /tmp/copy')
    check_in('-rw-', vm.out('ls -l /tmp/plain'))
    check_in('-rw-', vm.out('ls -l /tmp/copy'))
