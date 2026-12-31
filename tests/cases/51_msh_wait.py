"""Measure the shell while its child sleeps."""
import re
import time
from c3test import *


def test_msh_wait_wakeups(vm):
    _, output = vm.sh("msh -c 'chello sleep 30000' &", ok=True)
    started = re.search(r'\[(\d+)\]', output)
    check(started is not None, "background msh pid: %r" % output)
    pid = int(started.group(1))

    def count():
        text = vm.out("cat /proc/wakeups")
        row = re.search(r'(?m)^%d (\d+) \d+ \d+ ' % pid, text)
        check(row is not None, "msh wakeups row: %r" % text)
        return int(row.group(1))

    try:
        time.sleep(0.5)
        before = count()
        start = time.monotonic()
        time.sleep(3)
        after = count()
        rate = (after - before) / (time.monotonic() - start)
        vm.notes.append("msh waiting for chello sleep 30000: %.2f wakeups/s" % rate)
        check(rate < 10, "msh wakes too often: %.2f/s" % rate)
    finally:
        vm.sh("kill %d" % pid)
