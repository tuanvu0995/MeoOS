"""Scheduling: does one task that computes without a pause starve the rest?

The bounds below are the ones asked for (100 ms on QEMU without hardware
acceleration); one core measures about 35 ms. The busy task above the shell starves it (SCHED-1).

What kernel/sched.c does today, by reading it: strict priorities (a ready task of higher priority always
runs first), a 10 ms time slice among tasks of equal priority, and a task that has just woken from a wait
runs before equals that only used up their slice. So a busy task at the priority of the shell (2) should
cost the shell at most about one slice per busy task, and a busy task ABOVE the shell starves it completely.

  C3_SMP=2                  processor cores of the machine (the test starts one busy task per core)
  C3_SCHED_BOUND_MS=100     longest acceptable answer time of the console and of the pointer under load
"""
import os
import re
import time
from c3test import *

BOOT = False            # the first test boots it itself
CORES = cores()
BOUND = float(os.environ.get('C3_SCHED_BOUND_MS', '100')) / 1000.0


def _echo_time(vm, tries=12):
    """Seconds from sending a key on the console until the shell has echoed it: (median, worst)."""
    times = []
    for i in range(tries):
        c = 'qwertyuiopas'[i % 12]
        m = vm.mark()
        t0 = time.time()
        vm.send(c)
        vm.expect(re.escape(c), 5, mark=m, what="the echo of a key typed on the console")
        times.append(time.time() - t0)
        time.sleep(0.05)
    vm.send('\x15')                                      # Ctrl-U: drop the typed line
    time.sleep(0.1)
    times.sort()
    return times[len(times) // 2], times[-1]


def _pointer_time(vm, tries=8):
    """Seconds from a pointer movement until the pointer is drawn at the new place: (median, worst)."""
    times = []
    for i in range(tries):
        x, y = 200 + 40 * i, 300 + 20 * (i % 3)
        before = vm.screendump().crop_bytes(x - 2, y - 2, 14, 18)
        t0 = time.time()
        vm.qmp_cmd('input-send-event', events=[
            {'type': 'abs', 'data': {'axis': 'x', 'value': (x * 32768 + 16384) // vm.screen[0]}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': (y * 32768 + 16384) // vm.screen[1]}}])
        end = t0 + 5
        while vm.screendump().crop_bytes(x - 2, y - 2, 14, 18) == before:
            check(time.time() < end, "the pointer was not drawn at %d,%d within 5 s" % (x, y))
        times.append(time.time() - t0)
    times.sort()
    return times[len(times) // 2], times[-1]


def _prios(vm, names):
    rows = [l.split() for l in vm.out('cat /proc/tasks').strip().split('\n')[1:]]
    return {r[6]: int(r[1]) for r in rows if r[6] in names}


def test_idle_response_times(vm):
    vm.boot(fresh_disk=True, timeout=90)
    vm.need_hooks()
    vm.wininfo()                                         # learns the screen size
    e, p = _echo_time(vm), _pointer_time(vm)
    vm.base = (e, p)
    vm.note("no load, %d core(s): console echo median %.0f ms, worst %.0f ms; pointer median %.0f ms, worst %.0f ms "
            "(the pointer figure includes taking screenshots)" % (CORES, e[0] * 1000, e[1] * 1000, p[0] * 1000, p[1] * 1000))
    vm.note("priorities: %s" % _prios(vm, ('sh', 'gui', 'init', 'tcpip', 'wdtd', 'idle')))


test_idle_response_times.timeout = 180


def test_busy_tasks_at_the_shells_priority(vm):
    """One busy task per core at the priority of the shell: everything must stay responsive."""
    pids = []
    for _ in range(CORES):
        st, out = vm.sh('sh -c "while true; do true; done" &')
        pids.append(int(re.search(r'\[(\d+)\]', out).group(1)))
    try:
        time.sleep(1.0)
        vm.note("busy tasks: %s (priority %s)" % (pids, sorted(set(int(l.split()[1]) for l in vm.out('cat /proc/tasks').split('\n')[1:]
                                                                   if l.split() and int(l.split()[0]) in pids))))
        e, p = _echo_time(vm), _pointer_time(vm)
        vm.note("under load: console echo median %.0f ms, worst %.0f ms; pointer median %.0f ms, worst %.0f ms" %
                (e[0] * 1000, e[1] * 1000, p[0] * 1000, p[1] * 1000))
        base_e, base_p = getattr(vm, 'base', ((0, 0), (0, 0)))
        check(e[1] - base_e[0] <= BOUND, "the console answered a key after %.0f ms with %d busy task(s) (%.0f ms without load, bound +%.0f ms)" %
              (e[1] * 1000, CORES, base_e[0] * 1000, BOUND * 1000))
        check(p[1] - base_p[0] <= BOUND, "the pointer followed after %.0f ms with %d busy task(s) (%.0f ms without load, bound +%.0f ms)" %
              (p[1] * 1000, CORES, base_p[0] * 1000, BOUND * 1000))
        w = vm.launch('counter', 'Counter', timeout=15)  # other tasks still start, draw and take clicks
        vm.click_text('+', w)
        check(vm.wait_text('1', w), "a click in an app was not handled while busy tasks run")
        vm.close_window(w)
    finally:
        for pid in pids:
            vm.sh('kill %d' % pid)


test_busy_tasks_at_the_shells_priority.timeout = 240


def test_busy_task_above_the_shells_priority(vm):
    """A task that never yields at a higher priority than the shell (kpanic spin: priority 3). With strict
    priorities the shell (2) and the display server (2) never run again. Listed as SCHED-1."""
    vm.note("priorities before: %s" % _prios(vm, ('sh', 'gui', 'init', 'tcpip', 'wdtd')))
    vm.send('kpanic spin\r')
    time.sleep(2.0)
    try:
        e = _echo_time(vm, tries=4)
        vm.note("with a spinning priority-3 task: console echo median %.0f ms, worst %.0f ms" % (e[0] * 1000, e[1] * 1000))
        check(e[1] <= 1.0, "the console needed %.0f ms to echo a key" % (e[1] * 1000))
    finally:
        vm.stop()                                        # nothing can end that task from inside


test_busy_task_above_the_shells_priority.timeout = 120
