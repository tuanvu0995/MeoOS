"""The shell and the common commands, over the serial console."""
import re
from c3test import *


def test_echo_and_status(vm):
    check_eq(vm.out('echo hello world'), 'hello world\n')
    check_eq(vm.sh('true')[0], 0, "status of true")
    check_eq(vm.sh('false')[0], 1, "status of false")
    st, out = vm.sh('nosuchcommand')
    check(st != 0, "an unknown command must fail")
    check_in('not found', out, "unknown command")


def test_pipes_and_redirects(vm):
    check_eq(vm.out('echo one two three | wc').split(), ['1', '3', '14'])
    vm.out('echo b > /tmp/s.txt; echo a >> /tmp/s.txt; echo b >> /tmp/s.txt')
    check_eq(vm.out('cat /tmp/s.txt | sort | uniq'), 'a\nb\n')
    check_eq(vm.out('sort /tmp/s.txt | uniq -c | wc -l').strip(), '2')
    check_eq(vm.out('grep -c b /tmp/s.txt').strip(), '2')
    check_eq(vm.out('head -n 1 /tmp/s.txt'), 'b\n')
    check_eq(vm.out('tail -n 1 /tmp/s.txt'), 'b\n')


def test_variables_and_arithmetic(vm):
    check_eq(vm.out('n=$((6*7)); echo calc=$n'), 'calc=42\n')
    check_eq(vm.out('X=abc; echo "${X}def" \'$X\''), 'abcdef $X\n')
    check_eq(vm.out('true && echo and=$?'), 'and=0\n')
    check_eq(vm.out('false || echo or=$?'), 'or=1\n')


def test_exported_variables_reach_programs(vm):
    def seen(cmd, name):                # what a program finds in its environment
        return vm.out('%s chello env %s' % (cmd, name)).split(' cwd=')[0]

    check_eq(seen('unset A; A=1;', 'A'), 'A=(unset)', "a variable that was not exported")
    check_eq(seen('export A;', 'A'), 'A=1', "exported after it was set")
    check_eq(seen('A=2;', 'A'), 'A=2', "an assignment keeps the export")
    check_eq(seen('unset A; A=3;', 'A'), 'A=(unset)', "unset removes the export")
    check_eq(seen('B=4', 'B'), 'B=4', "NAME=value before a command")
    check_eq(vm.out('echo "[$B]"'), '[]\n', "... is for that command only")
    check_eq(seen('', 'PATH'), 'PATH=/system/apps', "the default PATH")
    check_eq(seen('export PATH=/tmp:/system/apps;', 'PATH'), 'PATH=/tmp:/system/apps')
    check_eq(vm.out("sh -c 'chello env PATH'").split(' cwd=')[0], 'PATH=/tmp:/system/apps', "a shell started from it")
    check_eq(vm.out("export C=5; echo | chello env C").split(' cwd=')[0], 'C=5', "a program in a pipeline")
    check_eq(vm.out('unset C PATH; export PATH=/system/apps; echo ok'), 'ok\n')


def test_control_flow(vm):
    check_eq(vm.out('for i in x y z; do echo for-$i; done'), 'for-x\nfor-y\nfor-z\n')
    check_eq(vm.out('if test -d /etc; then echo dir; else echo nodir; fi'), 'dir\n')
    check_eq(vm.out('i=0; while [ $i -lt 3 ]; do i=$((i+1)); done; echo $i'), '3\n')


def test_loop_exit_status(vm):
    check_eq(vm.out('i=0; while [ $i -lt 2 ]; do i=$((i+1)); done; echo st=$?'), 'st=0\n', "status after a while loop that ended normally")
    check_eq(vm.out('false; while false; do true; done; echo st=$?'), 'st=0\n', "a while loop that never ran")
    check_eq(vm.out('i=0; while [ $i -lt 1 ]; do i=1; false; done; echo st=$?'), 'st=1\n', "the status of the body")
    check_eq(vm.out('until true; do false; done; echo st=$?'), 'st=0\n', "an until loop that never ran")
    check_eq(vm.out('false; for x in; do true; done; echo st=$?'), 'st=0\n', "a for loop without words")
    check_eq(vm.out('for x in a b; do test $x = a; done; echo st=$?'), 'st=1\n', "the status of the last run")
    check_eq(vm.out('for x in a; do false; break; done; echo st=$?'), 'st=0\n', "a loop left with break")


def test_if_exit_status(vm):
    check_eq(vm.out('if false; then true; fi; echo st=$?'), 'st=0\n', "an if without a branch that ran")
    check_eq(vm.out('if true; then false; fi; echo st=$?'), 'st=1\n', "the status of the branch")
    check_eq(vm.out('if false; then true; else false; fi; echo st=$?'), 'st=1\n', "the status of the else branch")
    check_eq(vm.out('if true; then echo a; elif true; then echo b; else echo c; fi'), 'a\n',
             "only one branch of if/elif/else runs")


def test_scripts(vm):
    vm.out("echo 'echo script=$1' > /tmp/s.sh")
    vm.out("echo 'echo twice=$((2*$1))' >> /tmp/s.sh")
    check_eq(vm.out('sh /tmp/s.sh 21'), 'script=21\ntwice=42\n')
    check_eq(vm.sh('sh -c "exit 5"')[0], 5, "exit status of sh -c")


def test_system_commands(vm):
    check(re.search(r'\bidle\b', vm.out('ps')), "ps does not list the idle task")
    check(re.search(r'Mem:\s+\d+\s+\d+\s+\d+', vm.out('free')), "free output")
    check(vm.out('uptime').strip(), "uptime prints nothing")
    check_in('meoos', vm.out('hostname'))
    check_in('MemTotal', vm.out('cat /proc/meminfo'))
    check(len(vm.out('dmesg').split('\n')) > 5, "dmesg is nearly empty")
    check_in('help', vm.out('help'))
    check_in('/', vm.out('df'))


def test_background_task_and_kill(vm):
    _, out = vm.sh('burn 30 &')
    m = re.search(r'\[?(\d+)\]?', out)
    check(m, "starting a background task did not print its PID: %r" % out)
    pid = None
    for p, name in vm.tasks().items():
        if name == 'burn':
            pid = p
    check(pid is not None, "burn is not in ps")
    vm.sh('kill %d' % pid, ok=True)
    wait_for(lambda: 'burn' not in vm.tasks().values(), 5, what="burn to end after kill")


def test_crashing_task_does_not_stop_the_system(vm):
    m = vm.mark()
    vm.sh('crash')
    vm.expect(r'task killed, kernel keeps running', 5, mark=m)
    check_eq(vm.out('echo still-alive'), 'still-alive\n')


def test_readonly_system_image(vm):
    m = vm.mark()
    _, out = vm.sh('rotest')
    log = vm.since(m)
    check('SUCCEEDED' not in log, "an app could write to the system image")
    check_eq(vm.out('echo still-alive'), 'still-alive\n')


def test_find_and_du(vm):
    vm.out('mkdir -p /tmp/f/a/b; echo x > /tmp/f/a/b/deep.txt; echo y > /tmp/f/top.txt')
    out = vm.out('find /tmp/f -name "*.txt"')
    check_in('/tmp/f/a/b/deep.txt', out)
    check_in('/tmp/f/top.txt', out)
    check(re.search(r'\d+\s+/tmp/f', vm.out('du -s /tmp/f')), "du -s output")
    vm.out('rm -r /tmp/f')


def test_long_command_line(vm):
    word = 'abcdefghij' * 15
    check_eq(vm.out('echo %s | wc -c' % word).strip(), '151')


def test_many_commands_leave_memory_alone(vm):
    vm.out('true')
    before = vm.meminfo()['MemUsed']
    for _ in range(40):
        vm.out('ls / | wc -l; echo x | grep x')
    after = vm.meminfo()['MemUsed']
    check(after - before < 64, "running 80 pipelines grew the heap by %d kB" % (after - before))


def test_meoinfo(vm):
    out = vm.out('meoinfo')
    for label in ('OS: MeoOS ', 'Kernel: build ', 'Uptime: ', 'Packages: ', 'Shell: sh', 'Resolution: ', 'CPU: ',
                  'Memory: ', 'Disk: '):
        check_in(label, out, "meoinfo")
    check_in('root@', out, "user and host")
    check('\x1b[' not in out, "no colour codes on the serial console: %r" % out)
    check_eq(vm.sh('meoinfo -x')[0], 2, "it takes no arguments")
