"""Output that does not fit on the disk: the shell says so and the command ends with a status other than 0.

The disk is small, so that one endless write fills it. littlefs drops a file that could not be completed, so
each case starts with the space free again.
"""
from c3test import *

BOOT = False


def _fails(vm, cmd):
    status, out = vm.sh(cmd, timeout=90)
    vm.sh('rm -f /root/big')
    check_in('No space', out, "the message of %r" % cmd)
    check(status != 0, "%r lost output and ended with status 0" % cmd)


def test_redirection_to_a_full_disk_fails(vm):
    vm.disk_mb = 16
    vm.boot(fresh_disk=True)
    _fails(vm, 'cat /dev/zero > /root/big')
    _fails(vm, 'cat /dev/zero >> /root/big')
    _fails(vm, 'cat /dev/zero | cat > /root/big')           # the last stage of a pipeline
    _fails(vm, 'cat /dev/zero | cat | cat >> /root/big')    # every stage in front of it stops too
    _fails(vm, 'cat /dev/zero | chello filter > /root/big') # a program as the last stage
    _fails(vm, 'yes %s | xargs echo > /root/big' % ('x' * 100))   # xargs runs no more commands; long words
                                                           # fill the disk in fewer of them
    _fails(vm, 'sh -c "cat /dev/zero" > /root/big')         # a script whose output is redirected


test_redirection_to_a_full_disk_fails.timeout = 400


def test_commands_with_their_own_files_fail(vm):
    _fails(vm, 'cp /dev/zero /root/big')
    _fails(vm, 'cat /dev/zero | tee /root/big > /dev/null')
    _fails(vm, 'cat /dev/zero | tee /root/big | cat > /dev/null')   # not the last stage


test_commands_with_their_own_files_fail.timeout = 200


def test_a_reader_that_leaves_is_not_an_error(vm):
    check_eq(vm.sh('yes | head -n 1 > /root/one')[0], 0, "a pipe closed by its reader")
    check_eq(vm.out('cat /root/one'), 'y\n', "what was written")
