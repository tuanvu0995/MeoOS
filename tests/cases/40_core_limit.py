"""The processor cores the kernel uses: all of them up to its limit (MAX_CPUS; MAX_CORES of tests/arch/<ARCH>.py),
and a machine with more says so and runs on the first ones. The run chooses the size of the machine:

  ARCH=amd64 C3_SMP=34 tests/run.sh 40_core_limit       above the limit of the PC kernel (32)
  (smptest needs cores that run at the same time: C3_QEMU_EXTRA="-accel tcg,thread=multi" where they are emulated)
  C3_SMP=9 tests/run.sh 40_core_limit                   above the limit on ARM64 (8); needs a GICv3 machine

Saves pictures of Task Manager with all the cores."""
import os
import re
from c3test import *

BOOT = False            # a machine with many emulated cores needs more time to start
LIMIT = load_arch().MAX_CORES
USED = min(cores(), LIMIT)


def test_every_core_up_to_the_limit_is_online(vm):
    vm.boot(fresh_disk=True, timeout=900)
    log = vm.since(0)
    online = sorted(int(n) for n in re.findall(r'\[smp\] cpu (\d+) online', log))
    check_eq(online, list(range(1, USED)), "the cores that came up beside core 0")
    left_out = re.findall(r'\[smp\] (\d+) processors found, (\d+) used: (\d+) over the limit of (\d+)', log)
    want = [(cores(), LIMIT, cores() - LIMIT, LIMIT)] if cores() > LIMIT else []
    check_eq([tuple(int(n) for n in line) for line in left_out], want, "the log line about cores left out")


test_every_core_up_to_the_limit_is_online.timeout = 1200


def test_proc_lists_every_core(vm):
    blocks = vm.out('cat /proc/cpuinfo', timeout=60).strip().split('\n\n')
    check_eq([b.split('\n')[0].split(':')[1].strip() for b in blocks], [str(i) for i in range(USED)], "/proc/cpuinfo")
    check(all('platform\t: ' in b for b in blocks), "a block of /proc/cpuinfo is cut short")
    lines = vm.out('cat /proc/cpus', timeout=60).strip().split('\n')
    check_eq(lines[0], 'cpus %d' % USED)
    check_eq([line.split()[0] for line in lines[1:]], ['cpu%d' % i for i in range(USED)], "/proc/cpus")
    check(all(re.fullmatch(r'cpu\d+ \d+ \d+', line) for line in lines[1:]), "a line of /proc/cpus is cut short")


def smptest_result(out, machine, host):
    """Check what smptest printed on a machine with that many cores, on a host with that many. Returns a note.

    With more cores than the host, how many of them run at the same moment is up to the host: that one figure is
    reported and not judged. Every other failure prints a "[smptest] FAILED" line of its own (fail() in kernel/smptest.c)."""
    lines = out.split('\n')
    for part in ('parallel', 'stress', 'reaping', 'full table'):
        check(any(line.startswith(part + ': ') for line in lines), "smptest did not finish: no line %r\n%s" % (part, out))
    share = re.search(r'^parallel: .* in (\d+\.\d+%) of their looks: (ok|NOT PARALLEL|one core)', out, re.M)
    check(share, "smptest printed no figure for cores that run at the same moment\n" + out)
    check('[smptest] FAILED' not in out, out)
    verdict = re.search(r'^smptest: (PASS|FAIL)$', out, re.M)
    check(verdict, "smptest printed no result\n" + out)
    note = ' | '.join(line for line in lines if line.startswith(('parallel', 'reaping', 'full table')))
    if machine > host:
        check(verdict[1] == 'PASS' or share[2] == 'NOT PARALLEL', out)
        return note + '\n        cores running at the same moment: %s, only reported: %d cores on a host with %d' % (
            share[1], machine, host)
    check(verdict[1] == 'PASS', out)
    return note


def test_smptest(vm):
    vm.note(smptest_result(vm.sh('smptest', timeout=900)[1], cores(), os.cpu_count()))


test_smptest.timeout = 1000


def test_task_manager_shows_every_core(vm):
    vm.need_hooks()
    w = vm.launch('taskmgr', 'Task Manager', timeout=60)
    for picture in ('taskmgr', 'taskmgr-details'):
        for i in (0, USED - 1):
            check(vm.wait_text('CPU%d' % i, w, timeout=30), "no meter for core %d" % i)
        button = vm.wait_text('End task', w, timeout=30)
        check(button.y + button.h <= w.y + w.top + w.h, "the panels push the End task button out of the window")
        vm.screendump(picture)
        if picture == 'taskmgr':
            vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2, button='right')
            vm.click_text('Show details', timeout=30)
            vm.wait_text('Disk', w, timeout=30)
    vm.close_window(w, timeout=30)


test_task_manager_shows_every_core.timeout = 300


def test_poweroff(vm):
    vm.send('poweroff\r')
    vm.wait_off(120)


test_poweroff.timeout = 150
