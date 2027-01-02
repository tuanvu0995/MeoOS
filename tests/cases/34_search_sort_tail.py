"""sort by field, tail -f, and the grep and find programs (docs/system/text-tools.md, docs/system/shell-commands.md)."""
import time
from c3test import *


def test_sort_by_field(vm):
    vm.out('printf "b:2\\na:10\\nc:1\\n" > /tmp/k')
    check_eq(vm.out('sort -t : -k 2n /tmp/k'), 'c:1\nb:2\na:10\n')
    check_eq(vm.out('sort -t : -k 2,2 -r -o /tmp/k /tmp/k; cat /tmp/k'), 'b:2\na:10\nc:1\n')


def test_tail_from_and_follow(vm):
    check_eq(vm.out('seq 1 5 | tail -n +4'), '4\n5\n')
    vm.out('echo first > /tmp/log')
    vm.sh('sh -c "sleep 1; echo later >> /tmp/log" &')
    mark = vm.mark()
    vm.send('tail -f /tmp/log\r')
    vm.expect(r'first[\s\S]*later', 15, mark=mark, what="the line added while following")
    vm.send('\x03')
    vm.expect(r'[#$] $', 10, mark=mark, what="the prompt after Ctrl-C")


def test_grep_and_find(vm):
    vm.out('mkdir -p /tmp/g/d; echo "one two" > /tmp/g/d/f; echo three >> /tmp/g/d/f')
    check_eq(vm.out('grep -rn -w two /tmp/g'), '/tmp/g/d/f:1:one two\n')
    check_eq(vm.out('grep -o -E "t(wo|hree)" /tmp/g/d/f'), 'two\nthree\n')
    check_eq(vm.sh('grep nothing /tmp/g/d/f')[0], 1)
    check_eq(vm.out('find /tmp/g -type f'), '/tmp/g/d/f\n')
    vm.out('find /tmp/g -name f -delete')
    check_eq(vm.out('find /tmp/g -type f'), '')
