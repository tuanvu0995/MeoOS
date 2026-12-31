"""Regression checks for shell expressions, assignments and history."""
import re
from c3test import *


def test_msh_review(vm):
    mark = vm.mark()
    vm.send('msh\r')
    vm.expect(r'\n[^\n]*msh[#$] ', 20, mark=mark)

    def line(command):
        mark = vm.mark()
        vm.send(command + '\r')
        vm.expect(r'\n[^\n]*msh[#$] ', 20, mark=mark)
        return vm.since(mark).replace('\r', '')

    try:
        check_in('yes', line('test -f /etc/hostname && test -d /etc && echo yes'), 'file tests')
        check_in('2', line('test x -eq 1; echo $?'), 'invalid integer status')
        check_in('2', line('test -bad x; echo $?'), 'unknown operator status')
        check_in('*.c', line('X=*.c; echo "$X"'), 'literal assignment')
        check_in('/tmp', line('A=1 cd /tmp; pwd'), 'builtin state persists')
        result = line('history | grep msh_history_marker')
        check(re.search(r'(?m)^\s*\d+  .*msh_history_marker', result) is not None, 'history pipeline output')
    finally:
        mark = vm.mark()
        vm.send('exit\r')
        vm.expect(r'\n[^\n]*[#$] ', 20, mark=mark)
