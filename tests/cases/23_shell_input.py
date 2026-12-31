"""A program's standard input from "< file", and the status of a pipeline on several cores.

The program that reads here is chello (user/tests/chello.c), which every TEST=1 image carries."""
import re
import time
from c3test import *


def _chello(vm):
    if vm.sh('chello args')[0] != 0:
        raise Skip("needs chello, part of a TEST=1 image")


def _sum(out):
    m = re.search(r'sum: (\d+) bytes, checksum ([0-9a-f]+)', out)
    check(m, "chello sum printed no result: %r" % out)
    return int(m.group(1)), m.group(2)


def test_program_reads_a_redirected_file_byte_for_byte(vm):
    _chello(vm)
    # random bytes, so Ctrl-C, Ctrl-D and NUL are among them
    out = vm.out('chello gen /tmp/in 100000')
    m = re.search(r'gen: (\d+) bytes, checksum ([0-9a-f]+)', out)
    check(m, "chello gen printed no result: %r" % out)
    check_eq(_sum(vm.out('chello sum < /tmp/in')), (100000, m.group(2)), "chello sum < file")
    vm.out('chello filter < /tmp/in > /tmp/copy')
    check_eq(_sum(vm.out('chello sum < /tmp/copy')), (100000, m.group(2)), "chello filter < file > file")
    check_eq(_sum(vm.out("sh -c 'chello sum' < /tmp/in"))[0], 100000, "a program in a script reads the script's input")
    vm.out(': > /tmp/empty')
    check_eq(_sum(vm.out('chello sum < /tmp/empty'))[0], 0, "an empty file ends at once")
    vm.out('rm /tmp/in /tmp/copy /tmp/empty')


def test_redirected_input_of_a_pipeline_reaches_the_first_stage(vm):
    _chello(vm)
    out = vm.out('chello gen /tmp/in 100000')
    checksum = re.search(r'checksum ([0-9a-f]+)', out).group(1)
    check_eq(_sum(vm.out('chello sum < /tmp/in | cat')), (100000, checksum), "a program as the first stage")
    check_eq(vm.out('cat < /tmp/in | wc -c').strip(), '100000', "a command as the first stage")
    check_eq(vm.out('wc -c < /tmp/in | cat').strip(), '100000', "a command that counts the file")
    vm.out('echo one > /tmp/in; echo two >> /tmp/in')
    check_eq(vm.out('cat < /tmp/in | cat > /tmp/copy; cat /tmp/copy'), 'one\ntwo\n', "with '>' on the last stage")
    check_eq(vm.out('sh -c "cat" < /tmp/in | wc -l').strip(), '2', "a script as the first stage")
    vm.out('rm /tmp/in /tmp/copy')


def test_ctrl_c_ends_a_program_reading_a_file(vm):
    _chello(vm)
    m = vm.mark()
    vm.send('chello filter < /dev/zero > /dev/null\r')
    time.sleep(1.0)
    vm.send('\x03')
    vm.expect(r'\^C\r?\n.*?[#$] ', 10, mark=m, what="the prompt after Ctrl-C")
    check_eq(vm.out('echo still-alive'), 'still-alive\n')


def test_program_without_redirect_reads_the_keyboard(vm):
    _chello(vm)
    m = vm.mark()
    vm.send('chello sum\r')
    time.sleep(0.5)
    vm.send('abc\r')
    time.sleep(0.2)
    vm.send('\x04')
    vm.expect(r'sum: 4 bytes', 10, mark=m, what="the sum of one typed line")
    check_eq(vm.out('echo still-alive'), 'still-alive\n')


def test_pipeline_status_is_the_last_stages(vm):
    # A stage that ended just as the shell looked at it was once taken for a killed one: status 1
    out = vm.out('i=0; bad=0; while [ $i -lt 300 ]; do echo x | grep x > /dev/null || bad=$((bad+1)); '
                 'i=$((i+1)); done; echo bad=$bad', timeout=90)
    check_eq(out, 'bad=0\n', "pipelines that matched but did not return 0")


test_pipeline_status_is_the_last_stages.timeout = 120
