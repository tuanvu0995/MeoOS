"""Stability: things that used to hang or take down the whole system.

The first two tests use no test hook, so they also run against a normal build:
    C3_KERNEL=<build dir>/c3os.elf python3 tests/run.py 07_stability.test_kill
  C3_KILL_FS_ROUNDS=40, C3_KILL_START_ROUNDS=60   how many kills each of them does
  C3_KILL_START_APPS="counter hellogui editor prefs"   the apps the second one starts and kills
"""
import os
import re
import time
from c3test import *


def _bg(vm, cmd):
    st, out = vm.sh(cmd + ' &')
    m = re.search(r'\[(\d+)\]', out)
    check(st == 0 and m, "could not start %r in the background: %r" % (cmd, out))
    return int(m.group(1))


def test_kill_during_file_operations(vm):
    """A task killed in the middle of a filesystem call used to keep the filesystem lock for ever: every later
    file operation hung, and so did the idle task (with interrupts off), which froze the whole system."""
    rounds = int(os.environ.get('C3_KILL_FS_ROUNDS', '40'))
    vm.out('mkdir -p /root/kfs')
    for i in range(rounds):
        pid = _bg(vm, 'sh -c "while true; do echo 0123456789 > /root/kfs/f%d; cat /root/kfs/f%d > /root/kfs/g; done"' % (i % 4, i % 4))
        time.sleep(0.05 + (i % 5) * 0.03)
        vm.sh('kill %d' % pid, ok=True)
        wait_for(lambda: vm.ended(pid), 8, step=0.05, what="the writer of round %d to end" % i)
        vm.out('echo round-%d > /root/kfs/check; cat /root/kfs/check' % i, timeout=8)
    check_eq(vm.out('echo done > /root/kfs/last; cat /root/kfs/last'), 'done\n', "file access after the kills")
    vm.out('rm -r /root/kfs')


test_kill_during_file_operations.timeout = 240


def test_kill_app_while_it_starts(vm):
    """An app reads its files (settings, fonts) while it starts: killing it right then must not hang anything."""
    rounds = int(os.environ.get('C3_KILL_START_ROUNDS', '60'))
    apps = os.environ.get('C3_KILL_START_APPS', 'counter hellogui editor prefs').split()
    for i in range(rounds):
        pid = _bg(vm, apps[i % len(apps)])
        if i % 4 == 3:
            time.sleep(1.0)                              # now and then a kill of the running app
        elif i % 2:
            time.sleep(0.02 * (i % 7))                   # or somewhere in its start-up (reading its files)
        elif i % 8 == 4:
            time.sleep(0.3)
        vm.sh('kill %d' % pid)
        wait_for(lambda: vm.ended(pid), 8, step=0.05, what="the app of round %d to end" % i)
    check_eq(vm.out('echo ok > /root/after-kills; cat /root/after-kills'), 'ok\n', "file access after the kills")


test_kill_app_while_it_starts.timeout = 240 + 3 * int(os.environ.get('C3_KILL_START_ROUNDS', '60'))


def test_kill_while_holding_another_kernel_lock(vm):
    """The postponed kill covers every kernel mutex, not only the filesystem lock: a task killed while it
    holds one keeps running until it has released it, and the next taker gets the lock at once."""
    vm.need_hooks()
    pid = _bg(vm, 'lockhold 1500')
    time.sleep(0.3)
    t0 = time.time()
    vm.sh('kill %d' % pid, ok=True)
    check(pid in vm.tasks(), "the task was torn down while it held the lock")
    out = vm.out('lockhold 0')                           # waits for the lock like any other task
    waited = int(re.search(r'locked after (\d+) ms', out).group(1))
    check(700 <= waited + (time.time() - t0) * 1000 and waited < 1600,
          "the lock should be released by its holder about 1.5 s after it was taken; the next task waited %d ms" % waited)
    wait_for(lambda: vm.ended(pid), 5, step=0.05, what="the killed lock holder to end after releasing")
    check('released' not in out.replace('released\n', '', 1), "unexpected output: %r" % out)
    out = vm.out('lockhold 0')
    check(int(re.search(r'locked after (\d+) ms', out).group(1)) < 50, "the lock is not free afterwards: %r" % out)


def _ending(vm):
    """Names of the tasks that have ended but are not yet collected (state 6 in /proc/tasks)."""
    return [l.split()[6] for l in vm.out('cat /proc/tasks').strip().split('\n')[1:] if l.split()[2] == '6']


def test_ended_tasks_are_collected_while_the_cpu_is_busy(vm):
    """Ended tasks used to be collected only by the idle task. With any task computing without a pause the
    idle task never runs, so finished and killed background jobs stayed in the task list ("Ending" in Task
    Manager) and kept their memory until the busy task ended."""
    vm.sh('burn 25 &')
    try:
        time.sleep(0.5)
        base = vm.heap()[0]
        vm.sh('sleep 1 &')                                   # ends by itself
        pid = _bg(vm, 'sleep 100')                           # is killed
        time.sleep(0.3)
        vm.sh('kill %d' % pid, ok=True)
        time.sleep(2.5)
        check('burn' in vm.tasks().values(), "the busy task ended too early for this test")
        check_eq(_ending(vm), [], "tasks still shown as ending 2.5 s after they ended, while the CPU is busy")
        check(abs(vm.heap()[0] - base) <= 512, "memory of the ended tasks was not given back: heap %+d bytes" % (vm.heap()[0] - base))
    finally:
        for p, n in vm.tasks().items():
            if n == 'burn':
                vm.sh('kill %d' % p)
