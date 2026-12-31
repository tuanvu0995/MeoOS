"""Memory: what the system uses when idle (checked against a baseline in the repository), what each app costs
while open, and that opening and closing apps gives every byte back.

  C3_UPDATE_BASELINE=1   write the measured idle figure to tests/baseline/memory-<ARCH>.json (after a change
                         that is meant to use more memory; commit the file with that change)
  C3_LEAK_ROUNDS=200     how often the leak test opens and closes an app
"""
import json
import os
import re
import time
from c3test import *

APPS = ('counter', 'hellogui', 'explorer', 'editor', 'taskmgr', 'prefs')
BASELINE = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'baseline',
                        'memory-%s.json' % os.environ.get('ARCH', 'arm64'))
IDLE_TOLERANCE = 0.05           # idle use may grow 5 % over the baseline before the test fails


def _settled(vm):
    """Heap use once it stops changing (ended tasks are collected a moment after they end)."""
    last = None
    for _ in range(20):
        cur = vm.heap()
        if cur == last:
            return cur
        last = cur
        time.sleep(0.3)
    return last


def test_idle_memory_against_baseline(vm):
    vm.out('true')
    used, blocks = _settled(vm)
    total = vm.meminfo()['MemTotal']
    vm.note("idle after boot to the desktop: %d kB used (%d heap blocks), %d kB managed by the kernel, QEMU RAM %s" %
            (used // 1024, blocks, total, vm.mem))
    if os.environ.get('C3_UPDATE_BASELINE') == '1':
        with open(BASELINE, 'w') as f:
            json.dump({'idle_used_bytes': used, 'idle_heap_blocks': blocks, 'memory': vm.mem}, f, indent=1)
            f.write('\n')
        vm.note("baseline written to %s" % BASELINE)
        return
    check(os.path.exists(BASELINE), "no baseline file %s: run once with C3_UPDATE_BASELINE=1 and commit it" % BASELINE)
    with open(BASELINE) as f:
        base = json.load(f)['idle_used_bytes']
    limit = int(base * (1 + IDLE_TOLERANCE))
    vm.note("baseline %d kB, limit %d kB (+%d %%)" % (base // 1024, limit // 1024, IDLE_TOLERANCE * 100))
    check(used <= limit, "idle memory use grew: %d bytes, baseline %d, limit %d. If the growth is intended, "
          "run with C3_UPDATE_BASELINE=1 and commit the new baseline." % (used, base, limit))
    if used < base * (1 - IDLE_TOLERANCE):
        vm.note("idle use is well below the baseline: consider updating it (C3_UPDATE_BASELINE=1)")


def test_memory_of_each_app(vm):
    # The page cache keeps a heap entry for each file once read. System Settings is the first here to read these
    # two, so read them before the baseline: that memory is a cache, not a leak
    vm.sh('cat /etc/hostname /etc/group')
    # So does what the first run of Files leaves (the same on the second and third run: nothing)
    w = vm.launch('explorer')
    time.sleep(0.8)
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what='explorer to end')
    base, _ = _settled(vm)
    for cmd in APPS:
        w = vm.launch(cmd)
        time.sleep(0.8)
        opened = vm.heap()[0]
        vm.close_window(w)
        wait_for(lambda: vm.ended(w.pid), 5, what="%s to end" % cmd)
        closed = _settled(vm)[0]
        vm.note("%-9s open: +%4d kB   after closing: %+d bytes" % (cmd, (opened - base) // 1024, closed - base))
        check_eq(closed - base, 0, "bytes still in use after opening and closing %s" % cmd)


test_memory_of_each_app.timeout = 120


def test_foreground_runs_and_crashes_leak_nothing(vm):
    """Commands run in the foreground, pipelines, a background command that ends by itself, and a task that
    faults: none may leave memory behind."""
    rounds = max(5, int(os.environ.get('C3_LEAK_ROUNDS', '200')) // 10)
    # the task of the "no driver" notice ends some time after the start and gives its stack back: not in between
    wait_for(lambda: 'drvnotice' not in vm.out('ps'), 90, what='the driver notice task to end')
    base = _settled(vm)[0]
    for i in range(rounds):
        vm.sh('hello')
        vm.sh('ls / | wc -l')
        vm.sh('guistress 3')                        # a foreground app that opens and closes windows
        vm.sh('sleep 0 &')
        vm.sh('crash')
    used = _settled(vm)[0]
    vm.note("%d rounds of foreground, pipeline, background and crashing commands: heap %+d bytes" % (rounds, used - base))
    check(abs(used - base) <= 512, "heap changed by %d bytes over %d rounds" % (used - base, rounds))


test_foreground_runs_and_crashes_leak_nothing.timeout = 180


def test_open_close_many_times(vm):
    """Open an app and end it, many times, three ways (close button, kill, kill at once): the heap must come
    back to where it started. A killed 'app &' used to leak about 3 kB each time."""
    rounds = int(os.environ.get('C3_LEAK_ROUNDS', '200'))
    base, base_blocks = _settled(vm)
    worst = 0
    for i in range(rounds):
        cmd = APPS[i % 2]                           # counter and hellogui: quick to start
        st, out = vm.sh(cmd + ' &')
        m = re.search(r'\[(\d+)\]', out)
        check(st == 0 and m, "round %d: could not start %s: %r" % (i, cmd, out))
        pid = int(m.group(1))
        how = i % 3
        if how == 0:                                # the close button
            w = wait_for(lambda: vm.window(pid=pid), 8, what="the window of round %d" % i)
            vm.click(*w.close)
        elif how == 1:                              # killed while it runs
            wait_for(lambda: vm.window(pid=pid), 8, what="the window of round %d" % i)
            vm.sh('kill %d' % pid)
        else:                                       # killed while it is still starting
            vm.sh('kill %d' % pid)
        wait_for(lambda: vm.ended(pid), 8, step=0.05, what="the app of round %d to end" % i)
        if i % 20 == 19:
            used = _settled(vm)[0]
            worst = max(worst, used - base)
            check(used - base < 4096, "after %d rounds the heap holds %d bytes more than at the start (%d bytes per round)" %
                  (i + 1, used - base, (used - base) // (i + 1)))
    used, blocks = _settled(vm)
    vm.note("%d open/close rounds: heap %+d bytes, %+d blocks (largest excess seen on the way: %d bytes)" %
            (rounds, used - base, blocks - base_blocks, worst))
    check(abs(used - base) <= 512, "heap changed by %d bytes over %d open/close rounds" % (used - base, rounds))
    check_eq(vm.windows(), [], "windows left behind")


test_open_close_many_times.timeout = 900
