"""The awk program (docs/system/awk.md)."""
from c3test import *


def test_awk(vm):
    vm.out('printf "a 1\\nb 2\\nc 3.5\\n" > /tmp/a')
    check_eq(vm.out("awk '{s += $2} END {print s, NR}' /tmp/a"), '6.5 3\n')
    check_eq(vm.out("cat /tmp/a | awk '$2 > 1 {printf \"%s=%.2f;\", $1, $2} END {print \"\"}'"), 'b=2.00;c=3.50;\n')
    check_eq(vm.out("awk 'BEGIN {print sqrt(2), 1/3, 7%3, 2^10}'"), '1.41421 0.333333 1 1024\n')
    vm.out("awk '{print $1 > \"/tmp/out\"}' /tmp/a")
    check_eq(vm.out('cat /tmp/out'), 'a\nb\nc\n')
    check_eq(vm.sh("awk 'BEGIN {exit 3}'")[0], 3)
    check_eq(vm.sh("awk '{' /tmp/a")[0], 2)
    check_eq(vm.sh("awk '{print}' /tmp/none")[0], 2)


def test_awk_floating_point_across_task_switches(vm):
    """Several at once, so that the kernel has to keep their registers apart."""
    program = "awk 'BEGIN {x = %d.5; for (i = 0; i < 400000; i++) s += x; print s / 400000}' > /tmp/fp%d &"
    for n in range(1, 5):
        vm.sh(program % (n, n))
    vm.sh('sleep 8')
    for n in range(1, 5):
        check_eq(vm.out('cat /tmp/fp%d' % n), '%d.5\n' % n)
