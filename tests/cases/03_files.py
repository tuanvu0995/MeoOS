"""Files: create, write, read back, delete, permissions, persistence across a reboot and a power cycle."""
import hashlib
import re
from c3test import *


def test_create_write_read_delete(vm):
    vm.out('echo hello > /root/a.txt; echo world >> /root/a.txt')
    check_eq(vm.out('cat /root/a.txt'), 'hello\nworld\n')
    check_eq(vm.out('wc /root/a.txt').split()[:3], ['2', '2', '12'])
    vm.out('rm /root/a.txt')
    check(vm.sh('cat /root/a.txt')[0] != 0, "a deleted file can still be read")
    check('a.txt' not in vm.out('ls /root'), "a deleted file is still listed")


def test_directories(vm):
    vm.out('mkdir -p /root/d/e/f; touch /root/d/e/f/x')
    check_eq(vm.out('ls /root/d/e/f').split(), ['x'])
    check(vm.sh('rmdir /root/d')[0] != 0, "rmdir removed a directory that is not empty")
    check(vm.sh('mkdir /root/d')[0] != 0, "mkdir of an existing directory must fail")
    vm.out('rm -r /root/d')
    check(vm.sh('ls /root/d')[0] != 0, "rm -r left the directory behind")


def test_copy_move(vm):
    vm.out('echo data > /root/src.txt; cp /root/src.txt /root/copy.txt; mv /root/src.txt /root/moved.txt')
    check_eq(vm.out('cat /root/copy.txt'), 'data\n')
    check_eq(vm.out('cat /root/moved.txt'), 'data\n')
    check(vm.sh('cat /root/src.txt')[0] != 0, "mv left the source file behind")
    vm.out('rm /root/copy.txt /root/moved.txt')


def test_overwrite_truncates(vm):
    vm.out('echo a-long-first-version > /root/o.txt; echo short > /root/o.txt')
    check_eq(vm.out('cat /root/o.txt'), 'short\n')
    vm.out('rm /root/o.txt')


def test_missing_files_fail_cleanly(vm):
    for cmd in ('cat /nope', 'rm /nope', 'cd /nope', 'cp /nope /root/x', 'ls /nope'):
        st, out = vm.sh(cmd)
        check(st != 0, "%r should fail" % cmd)


def test_larger_file_checksum(vm):
    # 400 lines of 50 bytes, written in appends; the hash must match what the host computes
    line = 'The quick brown fox jumps over the lazy dog 0123'
    vm.out('rm -f /root/big.txt; i=0; while [ $i -lt 400 ]; do echo "%s" >> /root/big.txt; i=$((i+1)); done; true' % line, timeout=60)
    want = hashlib.sha256(((line + '\n') * 400).encode()).hexdigest()
    check_eq(vm.out('sha256sum /root/big.txt').split()[0], want, "sha256 of a 19.6 kB file")
    check_eq(vm.out('wc -c /root/big.txt').split()[0], str(len(line + '\n') * 400), "size")


test_larger_file_checksum.timeout = 90


def test_many_small_files(vm):
    vm.out('mkdir /root/many; i=0; while [ $i -lt 60 ]; do echo $i > /root/many/f$i; i=$((i+1)); done; true', timeout=60)
    check_eq(vm.out('ls /root/many | wc -l').strip(), '60')
    check_eq(vm.out('cat /root/many/f59'), '59\n')


def test_df_counts_usage(vm):
    out = vm.out('df')
    m = re.search(r'(\d+)\s+(\d+)\s+(\d+)\s+(\d+)%', out)
    check(m, "df output not understood: %r" % out)
    total, used, free = int(m.group(1)), int(m.group(2)), int(m.group(3))
    check(0 < used < total and free > 0, "df numbers make no sense: %r" % out)


def test_permissions_for_a_normal_user(vm):
    if vm.sh('id bob')[0] != 0:
        vm.out('useradd bob')
    vm.out('echo secret > /root/secret.txt; chmod 600 /root/secret.txt')
    m = vm.mark()
    vm.send('su bob\r')
    vm.expect(r'\$ ', 5, mark=m, what="bob's prompt")
    try:
        check_eq(vm.out('whoami'), 'bob\n')
        st, out = vm.sh('cat /etc/shadow')
        check(st != 0 and 'Permission denied' in out, "bob can read /etc/shadow: %r" % out)
        check(vm.sh('cat /root/secret.txt')[0] != 0, "bob can read root's private file")
        check(vm.sh('echo x > /etc/x')[0] != 0, "bob can write in /etc")
        check(vm.sh('rm /etc/passwd')[0] != 0, "bob can delete /etc/passwd")
        vm.out('echo mine > /home/bob/note.txt')
        check_eq(vm.out('cat /home/bob/note.txt'), 'mine\n')
        st, out = vm.sh('reboot')
        check(st != 0, "bob can reboot the system")
    finally:
        m = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 5, mark=m, what="root's prompt after exit")
    check_eq(vm.out('whoami'), 'root\n')


def test_persistence_across_reboot(vm):
    vm.out('echo keep-me > /root/keep.txt; mkdir -p /root/keepdir; echo inner > /root/keepdir/in.txt')
    vm.reboot()
    check_eq(vm.out('cat /root/keep.txt'), 'keep-me\n', "file after reboot")
    check_eq(vm.out('cat /root/keepdir/in.txt'), 'inner\n', "file in a directory after reboot")
    check_eq(vm.out('ls /root/many | wc -l').strip(), '60', "the 60 files after reboot")
    check_in('uid=', vm.out('id bob'), "the user created before the reboot")


def test_persistence_across_power_cycle(vm):
    vm.out('echo cold > /root/cold.txt')
    vm.out('sync')                      # a write is promised to survive only once it was synced
    vm.power_cut()
    vm.boot_again()                     # waits for the display server's start message too: it would mix into output
    check_eq(vm.out('cat /root/cold.txt'), 'cold\n', "file after switching the machine off and on")
    check_eq(vm.out('cat /root/keep.txt'), 'keep-me\n', "older file after a power cycle")


def test_deleted_files_stay_deleted(vm):
    vm.out('rm -r /root/many /root/keepdir /root/keep.txt /root/cold.txt /root/big.txt', timeout=60)
    vm.reboot()
    out = vm.out('ls /root')
    for name in ('many', 'keepdir', 'keep.txt', 'cold.txt', 'big.txt'):
        check(name not in out.split(), "%s came back after a reboot" % name)
