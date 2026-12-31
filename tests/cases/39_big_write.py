"""A large file is written, synced and read back the same after a restart, also on a machine whose memory is
smaller than the file, and no commit of the file system fails on the way."""
from c3test import *

BOOT = False            # this file sets the size of the disk and of the machine before it starts
MB = 220


def _write_and_restart(vm, memory=None):
    vm.disk_mb = 1024
    if memory:
        vm.mem = memory
    vm.boot(fresh_disk=True, timeout=300)
    vm.out('head -c %d /dev/urandom > /root/big' % (MB << 20), timeout=900)
    before = vm.out('sha256sum /root/big', timeout=900).split()[0]
    vm.out('sync', timeout=600)
    vm.reboot(timeout=300)
    check_eq(vm.out('sha256sum /root/big', timeout=900).split()[0], before, "the file after a restart")
    log = vm.since(0)
    check('commit failed' not in log and 'takes no more changes' not in log,
          "a commit failed:\n" + '\n'.join(line for line in log.splitlines() if 'senfs' in line))


def test_a_large_file_survives_a_restart(vm):
    _write_and_restart(vm)


test_a_large_file_survives_a_restart.timeout = 2400


def test_a_file_larger_than_memory(vm):
    vm.stop()
    _write_and_restart(vm, memory='192M')


test_a_file_larger_than_memory.timeout = 2400
