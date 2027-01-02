"""The second group of small commands, the pagers in a pipeline, and watch (docs/system/text-tools.md)."""
import time
from c3test import *


def test_text_commands(vm):
    check_eq(vm.out('seq 1 3 | tac'), '3\n2\n1\n')
    check_eq(vm.out('echo abc | rev'), 'cba\n')
    check_eq(vm.out('seq 1 4 | paste - -'), '1\t2\n3\t4\n')
    check(int(vm.out('nproc')) >= 1, "nproc")  # as many as the machine has


def test_less_in_a_pipeline_reads_the_keys(vm):
    mark = vm.mark()
    vm.send('seq 1 200 | less\r')
    vm.expect(r'1\r*\n2\r*\n[\s\S]*:', 10, mark=mark, what="the first screen")
    mark = vm.mark()
    vm.send('G')
    vm.expect(r'\(END\)', 10, mark=mark, what="the last screen after G")
    mark = vm.mark()
    vm.send('q')
    vm.expect(r'[#$] ', 10, mark=mark, what="the prompt after q")
    mark = vm.mark()
    vm.send('seq 1 200 | less\r')
    vm.expect(r':', 10, mark=mark)
    vm.send('\x03')
    vm.expect(r'\^C[\s\S]*[#$] ', 10, mark=mark, what="Ctrl-C ends the pipeline")
    check_eq(vm.out('seq 1 3 | less | cat'), '1\n2\n3\n', "piped on: copied through")


def test_watch_ends_with_ctrl_c(vm):
    mark = vm.mark()
    vm.send('watch -n 0.5 echo tick\r')
    vm.expect(r'tick[\s\S]*tick[\s\S]*tick', 10, mark=mark, what="three runs")
    vm.send('\x03')
    vm.expect(r'[#$] $', 10, mark=mark, what="the prompt after Ctrl-C")
    check_eq(vm.out('echo alive'), 'alive\n')


def test_files(vm):
    vm.out('mkdir -p /tmp/m; cd /tmp/m; printf "a\\nb\\nc\\n" > x; printf "b\\nd\\n" > y')
    check_eq(vm.out('nl -w 1 -s : x'), '1:a\n2:b\n3:c\n')
    check_eq(vm.out('paste -d , x y'), 'a,b\nb,d\nc,\n')
    check_eq(vm.out('comm -12 x y'), 'b\n')
    check_in('61 62 63', vm.out('echo -n abc | od -A n -t x1'))
    vm.out('split -l 2 x part.')
    check_eq(vm.out('cat part.aa'), 'a\nb\n')
    check_eq(vm.out('cat part.ab'), 'c\n')


def test_errors(vm):
    for command in ('tac /tmp/none', 'rev /tmp/none', 'od /tmp/none', 'comm /tmp/none /tmp/none',
                    'paste /tmp/none', 'nl /tmp/none', 'split /tmp/none', 'less /tmp/none'):
        check(vm.sh(command)[0] != 0, "%s must fail" % command)
    check_eq(vm.sh('killall no-such-task')[0], 1)


def test_killall(vm):
    vm.sh('burn 60 &')
    wait_for(lambda: vm.sh('pgrep -x burn')[0] == 0, 5, what="burn to start")
    vm.out('killall burn')
    wait_for(lambda: vm.sh('pgrep -x burn')[0] == 1, 5, what="burn to end")


def test_a_programs_errors_stay_out_of_pipes_and_files(vm):
    check_eq(vm.sh('cmp /tmp/none /tmp/none 2> /tmp/e > /tmp/o')[0], 2)
    check_in('cmp: ', vm.out('cat /tmp/e'), "the message went to 2>")
    check_eq(vm.out('cat /tmp/o'), '', "and not to >")
    check_in('cmp: ', vm.sh('cmp /tmp/none /tmp/none | wc -l')[1], "a message in front of a pipe is on the terminal")
    check_eq(vm.out('cmp /tmp/none /tmp/none 2>&1 | wc -l').strip(), '1', "unless 2>&1")
