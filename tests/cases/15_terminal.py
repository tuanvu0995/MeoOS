"""The Terminal app: a shell in a window.

Status: run and passing. The Terminal draws its text with its own glyphs, which the uidump hook does not see, so
what happens in it is checked through files it writes, read on the serial console.
"""
import time
from c3test import *


def _open(vm):
    w = vm.launch('terminal', 'Terminal')
    time.sleep(0.8)                                  # the shell in it needs a moment before it reads keys
    return w


def _line(vm, text):
    vm.type(text)
    vm.key('ret')


def _file(vm, path):
    return wait_for(lambda: vm.sh('cat %s' % path)[0] == 0 and vm.out('cat %s' % path), 8,
                    what="%s to be written from the Terminal" % path)


def _used(vm):
    """Memory in use in kB, without the file system's cache: it grows with what was read and written and stays."""
    m = vm.meminfo()
    return m['MemUsed'] - m['FsCache']


def test_typed_commands_run(vm):
    _open(vm)
    _line(vm, 'echo from-the-terminal > /root/t1')
    check_eq(_file(vm, '/root/t1'), 'from-the-terminal\n', "what the command typed in the Terminal wrote")


def test_line_editing_keys(vm):
    _line(vm, 'echo wrong')
    vm.type('echo abX')
    vm.key('backspace')
    _line(vm, 'c > /root/t2')
    check_eq(_file(vm, '/root/t2'), 'abc\n', "Backspace in the typed line")


def test_ctrl_c_stops_the_running_command(vm):
    _line(vm, 'sleep 600')
    time.sleep(0.5)
    vm.key('ctrl', 'c')
    time.sleep(0.3)
    _line(vm, 'echo after > /root/t3')
    check_eq(_file(vm, '/root/t3'), 'after\n', "a command typed after Ctrl+C")


def test_ctrl_c_ends_the_foreground_group_only(vm):
    """Needs the test programs (make TEST_IMAGE=1); skipped otherwise."""
    if vm.sh('which pgrptest')[0]:
        raise Skip('this image has no pgrptest (build with TEST_IMAGE=1)')
    _line(vm, 'pgrptest fg > /root/t5')
    wait_for(lambda: 'pgrptest: waiting' in vm.sh('cat /root/t5')[1], 10, what="the child to have the terminal")
    vm.key('ctrl', 'c')
    wait_for(lambda: 'child ended by 2, I go on' in vm.sh('cat /root/t5')[1], 10,
             what="the program that handed the terminal over to go on")
    _line(vm, 'echo back > /root/t6')
    check_eq(_file(vm, '/root/t6'), 'back\n', "a command typed after it")


def test_much_output_leaves_the_terminal_working(vm):
    _line(vm, 'i=0; while [ $i -lt 600 ]; do i=$((i+1)); echo line-$i-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa; done; echo done > /root/t4')
    check_eq(wait_for(lambda: vm.sh('test -s /root/t4')[0] == 0 and vm.out('cat /root/t4'), 40,
                      what="600 lines of output to end"), 'done\n', "after much output")
    check(vm.window('Terminal') is not None, "the Terminal window is gone")


test_much_output_leaves_the_terminal_working.timeout = 90


def test_exit_closes_the_window(vm):
    w = vm.window('Terminal')
    _line(vm, 'exit')
    vm.wait_no_window(pid=w.pid)
    wait_for(lambda: vm.ended(w.pid), 5, what="the Terminal to end")


def test_ctrl_d_logs_out(vm):
    w = _open(vm)
    vm.key('ctrl', 'd')
    vm.wait_no_window(pid=w.pid)


def test_close_button_ends_the_session(vm):
    w = _open(vm)
    _line(vm, 'sleep 500')
    time.sleep(0.5)
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 8, what="the Terminal to end")
    wait_for(lambda: 'sleep' not in vm.tasks().values(), 8, what="the command running in it to end")


def test_four_terminals_and_their_memory(vm):
    """At most four at once (PTY_MAX); all can be opened, used and closed again."""
    vm.out('true')
    base = _used(vm)
    windows = []
    for n in range(4):
        w = _open(vm)
        windows.append(w)
        _line(vm, 'echo %d > /root/t-%d' % (n, n))
        check_eq(_file(vm, '/root/t-%d' % n), '%d\n' % n, "terminal %d" % (n + 1))
    for w in reversed(windows):
        vm.close_window(w)
        wait_for(lambda: vm.ended(w.pid), 8, what="a Terminal to end")
    wait_for(lambda: _used(vm) - base < 64, 8, what="memory in use to return to %d kB" % base)


test_four_terminals_and_their_memory.timeout = 90


def test_starts_in_the_folder_it_is_given(vm):
    """`terminal <folder>`, as Files starts it: the folder is data, whatever its name holds."""
    folder = '/root/pt dir é (a; b) $(x)'
    vm.out("mkdir '%s'" % folder)
    w = vm.launch("terminal '%s'" % folder, 'Terminal')
    time.sleep(0.8)
    _line(vm, 'pwd > /root/t-where')
    check_eq(_file(vm, '/root/t-where'), folder + '\n', "the folder the shell started in")
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 8, what="the Terminal to end")
    vm.out("rmdir '%s'" % folder)


def test_pty_system_calls(vm):
    """user/tests/ptytest.c, which also covers the start folders that are refused (tools/pty-test.py has the rest)."""
    status, out = vm.sh('ptytest', 90)
    if status == 127:
        raise Skip('the image has no test programs (make TESTS=1)')
    check(status == 0 and 'all pty tests passed' in out, out)


test_pty_system_calls.timeout = 120
