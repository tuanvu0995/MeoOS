"""A locked account cannot give itself its first password; passwd says so before asking for one."""
from c3test import *


def test_passwd_of_a_locked_account(vm):
    vm.out('useradd locked')
    mark = vm.mark()
    vm.send('su locked\r')
    vm.expect(r'\$ ', 10, mark=mark, what="the shell of the locked account")
    mark = vm.mark()
    vm.send('passwd\r')
    vm.expect(r'an administrator must set the first password[\s\S]*\$ ', 10, mark=mark, what="why passwd refuses")
    check('New password' not in vm.since(mark), "a password was asked for: %r" % vm.since(mark))
    mark = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=mark, what="root's prompt")
