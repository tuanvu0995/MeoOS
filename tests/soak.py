#!/usr/bin/env python3
"""Soak test: use the system for a long time and watch for hangs and for memory that does not come back.

    tests/soak.py [minutes]            (default 30; needs a TEST=1 image: tests/run.sh builds one)

One round opens and closes every app (close button, then kill), creates, copies, reads and deletes files, and
runs some commands and pipelines. Every REBOOT_EVERY rounds the system is restarted (same disk) and the files
written before the restart are checked. After each round the kernel heap is measured.

It fails (exit status 1) when
  - the system stops answering: every step has a time limit, and where the CPU was is written to the log;
  - the heap keeps growing: it is compared with the heap after the first round since the last restart, and may
    exceed it by LEAK_LIMIT bytes;
  - a file read back differs from what was written, or the disk is formatted again at a restart.

Environment: the same as tests/run.sh (ARCH, BUILD, C3_KERNEL, C3_MEM, C3_OUT, ...), and
  C3_SOAK_REBOOT_EVERY=10     rounds between restarts (0: never)
  C3_SOAK_LEAK_LIMIT=65536    bytes the heap may stay above its level after the first round
Output: one line per round on the terminal, and <out>/soak.csv (seconds, round, heap bytes, heap blocks, tasks).

Checked: 5 minutes on ARM64 with 2 cores under HVF (docs/kernel/smp.md).
"""
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from c3test import *                    # noqa: E402,F401
from c3test.vm import Vm                # noqa: E402

APPS = ('counter', 'hellogui', 'explorer', 'editor', 'taskmgr', 'prefs')
DIR = '/root/soak'


def settled_heap(vm):
    last = None
    for _ in range(20):
        cur = vm.heap()
        if cur == last:
            return cur
        last = cur
        time.sleep(0.3)
    return last


def apps_round(vm, n):
    for i, cmd in enumerate(APPS):
        w = vm.launch(cmd, timeout=15)
        if (n + i) % 2:
            vm.close_window(w, timeout=10)
        else:
            vm.sh('kill %d' % w.pid, ok=True)
            vm.wait_no_window(pid=w.pid, timeout=10)
        wait_for(lambda: vm.ended(w.pid), 10, what="%s to end" % cmd)


def files_round(vm, n):
    text = 'soak-%d-' % n + 'abcdefghij' * 5
    vm.out('mkdir -p %s; echo %s > %s/f%d' % (DIR, text, DIR, n % 8))
    vm.out('cp %s/f%d %s/copy; cat %s/copy > %s/again' % (DIR, n % 8, DIR, DIR, DIR), timeout=30)
    check_eq(vm.out('cat %s/again' % DIR), text + '\n', "a file copied twice in round %d" % n)
    vm.out('rm %s/copy %s/again' % (DIR, DIR))
    vm.out('echo %s > %s/keep' % (text, DIR))
    return text


def commands_round(vm):
    vm.out('ls / | wc -l; ps | grep init; echo x | sort | uniq')
    vm.sh('hello')
    vm.sh('sleep 0 &')
    vm.sh('crash')                      # a faulting task must cost nothing


def main():
    minutes = float(sys.argv[1]) if len(sys.argv) > 1 else 30.0
    reboot_every = int(os.environ.get('C3_SOAK_REBOOT_EVERY', '10'))
    leak_limit = int(os.environ.get('C3_SOAK_LEAK_LIMIT', '65536'))
    out = os.environ.get('C3_OUT') or os.path.join(os.path.dirname(os.path.abspath(__file__)), 'out',
                                                   'soak-' + time.strftime('%Y%m%d-%H%M%S'))
    vm = Vm(out, name='soak')
    t0 = time.time()
    n = reboots = 0
    base = None
    peak_over = 0
    kept = None
    csv = None
    try:
        vm.boot(fresh_disk=True, timeout=90)
        csv = open(os.path.join(out, 'soak.csv'), 'w')
        csv.write('seconds,round,heap_bytes,heap_blocks,tasks\n')
        while time.time() - t0 < minutes * 60:
            n += 1
            apps_round(vm, n)
            kept = files_round(vm, n)
            commands_round(vm)
            used, blocks = settled_heap(vm)
            tasks = len(vm.tasks())
            if base is None:
                base = used
            over = used - base
            peak_over = max(peak_over, over)
            csv.write('%d,%d,%d,%d,%d\n' % (time.time() - t0, n, used, blocks, tasks))
            csv.flush()
            print("round %4d  %5.0f s  heap %8d bytes (%+d since the first round after the last restart)  %d tasks" %
                  (n, time.time() - t0, used, over, tasks), flush=True)
            check(over <= leak_limit, "round %d: the heap is %d bytes above its level after the first round (limit %d)" %
                  (n, over, leak_limit))
            check_eq(vm.windows(), [], "windows left open after round %d" % n)
            if reboot_every and n % reboot_every == 0:
                m = vm.mark()
                vm.send('reboot\r')
                vm.expect(r'meoos login: ', 90, mark=m, what="the login prompt after the restart of round %d" % n)
                check('formatting' not in vm.since(m), "the disk was formatted again at the restart of round %d" % n)
                vm.login()
                vm.expect(r'\[gui\] [^\n]*\n', 20, mark=m, what="the display server after the restart")
                check_eq(vm.out('cat %s/keep' % DIR), kept + '\n', "a file written before the restart of round %d" % n)
                reboots += 1
                base = None             # a new boot has its own level
        print("\nsoak passed: %d rounds, %d restarts, %.0f minutes, largest heap excess %d bytes; numbers in %s" %
              (n, reboots, (time.time() - t0) / 60, peak_over, os.path.join(out, 'soak.csv')))
        return 0
    except TestFailure as e:
        print("\nSOAK FAILED in round %d after %.0f s: %s" % (n, time.time() - t0, e))
        try:
            if vm.alive() and vm.sh('true', timeout=5)[0] != 0:
                raise TestFailure("no answer")
        except Exception:
            try:
                print("the system no longer answers.\n" + vm.hang_report())
            except Exception:
                pass
        try:
            if vm.alive():
                vm.screendump('soak-failure')
        except Exception:
            pass
        print("console log and screenshot: %s" % out)
        return 1
    finally:
        if csv:
            csv.close()
        vm.cleanup()


if __name__ == '__main__':
    sys.exit(main())
