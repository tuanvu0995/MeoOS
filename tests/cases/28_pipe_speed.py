"""A pipeline moves data in blocks large enough not to be many times slower than the same copy without one.

The bound is a ratio between two copies made one after the other on the same machine, so that a loaded host does
not decide the result."""
import time
from c3test import *


def _seconds(vm, cmd):
    t0 = time.time()
    vm.out(cmd, timeout=300)
    return time.time() - t0


def test_a_pipeline_is_not_many_times_slower(vm):
    vm.out('head -c 4194304 /dev/zero > /tmp/in', timeout=300)
    direct = min(_seconds(vm, 'cat /tmp/in > /tmp/out') for _ in range(3))
    piped = min(_seconds(vm, 'cat /tmp/in | cat > /tmp/out') for _ in range(3))
    vm.note("4 MB: %.2f s without a pipe, %.2f s through one" % (direct, piped))
    check_eq(vm.out('wc -c < /tmp/out').strip(), '4194304', "every byte arrived")
    check(piped < 8 * direct + 1.0, "through a pipe %.2f s, without %.2f s" % (piped, direct))
    vm.out('rm /tmp/in /tmp/out')


test_a_pipeline_is_not_many_times_slower.timeout = 900
