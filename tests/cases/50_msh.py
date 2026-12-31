"""The first user-process shell. Start it from the existing shell on the serial console."""
import re
import time
from c3test import *


def line(vm, command):
    mark = vm.mark()
    vm.send(command + '\r')
    vm.expect(r'\n[^\n]*msh[#\$] ', 20, mark=mark, what="the msh prompt")
    return vm.since(mark).replace('\r', '').split('\n', 1)[-1]


def test_msh_language_and_history(vm):
    mark = vm.mark()
    vm.send('msh\r')
    vm.expect(r'\n[^\n]*msh[#\$] ', 20, mark=mark, what="msh to start")
    try:
        check_in('hello world', line(vm, 'echo "hello world"'), "quoted text")
        check_in('hello', line(vm, 'echo hello | grep hello'), "pipeline output")
        line(vm, 'echo marker > /tmp/msh-out; echo marker >> /tmp/msh-out')
        check_in('marker', line(vm, 'grep marker < /tmp/msh-out'), "redirected file")
        check_in('two', line(vm, 'export MSH_TEST=two; msh -c \'echo $MSH_TEST\''), "export to child")
        check_in('/', line(vm, 'msh -c "pwd"'), "PATH lookup")
        check_in('/tmp/msh-out', line(vm, 'echo /tmp/msh-*'), "wildcard")
        line(vm, 'grep missing /tmp/msh-no-such-file 2> /tmp/msh-error')
        check_in('msh-no-such-file', line(vm, 'grep msh-no-such-file < /tmp/msh-error'), "error redirection")
        check_in('/', line(vm, 'echo "$(pwd)"'), "command substitution")
        check_in('1', line(vm, 'X=$(false); echo $?'), "substitution status")
        check_in('old', line(vm, 'X=old; echo "$(X=new)"; echo $X'), "substitution isolation")
        check_in('value', line(vm, 'X=value; echo $X'), "assignment")
        check_in('yes', line(vm, 'false || true && echo yes'), "builtin conditions")
        check_in('abc', line(vm, "echo -ne 'abc'"), "echo options")
        check_in('hello', line(vm, 'echo hello 1> /tmp/msh-one; grep hello /tmp/msh-one'), "descriptor redirect")

        stats = line(vm, 'grep " /system/apps/msh" /proc/procs')
        match = re.search(r'(?m)^(\d+(?: \S+)+) /system/apps/msh(?:\r?$)', stats)
        check(match is not None, "msh process memory: %r" % stats)
        fields = match.group(1).split()
        vm.notes.append("msh RSS %s KB, private %s KB, page tables %s KB" % tuple(fields[5:8]))
        mark = vm.mark()
        vm.send('chello sleep 30000\r')
        time.sleep(0.5)
        vm.send('\x03')
        vm.expect(r'\n[^\n]*msh[#\$] ', 20, mark=mark, what="msh after Ctrl-C")
        check_in('130', line(vm, 'echo $?'), "interrupt status")
        mark = vm.mark()
        vm.send('msh -c "echo running"\r')
        vm.expect(r'\n[^\n]*msh[#\$] ', 20, mark=mark, what="the child to finish")
        line(vm, 'history')
    finally:
        mark = vm.mark()
        vm.send('exit\r')
        vm.expect(r'\n[^\n]*[#\$] ', 20, mark=mark, what="the original shell")
    mark = vm.mark()
    vm.send('msh\r')
    vm.expect(r'\n[^\n]*msh[#\$] ', 20, mark=mark, what="msh to restart")
    try:
        check_in('echo "hello world"', line(vm, 'history'), "saved history")
    finally:
        mark = vm.mark()
        vm.send('exit\r')
        vm.expect(r'\n[^\n]*[#\$] ', 20, mark=mark, what="the original shell")
