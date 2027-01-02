"""The sed program (docs/system/text-tools.md)."""
from c3test import *


def test_sed(vm):
    check_eq(vm.out('seq 1 4 | sed -n "2,3p"'), '2\n3\n')
    check_eq(vm.out('echo "a=1" | sed -E "s/(.)=(.)/\\2:\\1/"'), '1:a\n')
    vm.out('printf "one\\n# note\\ntwo\\n" > /tmp/s')
    vm.out('sed -i.bak "/^#/d; s/o/O/g" /tmp/s')
    check_eq(vm.out('cat /tmp/s'), 'One\ntwO\n')
    check_eq(vm.out('cat /tmp/s.bak'), 'one\n# note\ntwo\n')
    check_eq(vm.sh('sed "s/a" /tmp/s')[0], 1)
