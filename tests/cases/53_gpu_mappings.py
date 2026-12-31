"""Mappings of buffers a device uses: whatever a program does with its mapping, the pages stay with the buffer.
The checks are in the test program user/tests/composetest.c ("composetest pages"), on the composer's layer buffer,
which needs no GPU."""
from c3test import *

RUNS = 4


def test_a_mapping_cannot_free_the_buffers_pages(vm):
    if vm.sh('which composetest')[0] != 0:
        raise Skip("needs the test programs of a TESTS=1 build")
    if not vm.meminfo()['PagesTotal']:
        raise Skip("this platform has no page pool")

    def run():
        out = vm.sh('composetest pages', 120)[1]
        check('composetest: pages: all passed' in out and 'FAIL' not in out, out)

    run()
    free = vm.meminfo()['PagesFree']
    for _ in range(RUNS):
        run()
    # the layer buffer is eight bytes for each pixel of the screen: kept once a run, it would show
    lost = free - vm.meminfo()['PagesFree']
    check(lost < 4096, "%d kB of the pool did not come back after %d runs" % (lost, RUNS))
    check('free of a free page' not in vm.sh('dmesg')[1], vm.sh('dmesg')[1])
