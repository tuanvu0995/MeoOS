"""What an ordinary user must not be able to do (replaces the permission checks of the removed security scripts).

A second user, bob, gets a shell with `su`. Everything here is tried with the built-in commands, which is what
the file modes and the root-only commands bind (docs/security/security.md, "Security model today").
"""
from c3test import *

BOB = 'bob-password-1'
ROOT = 'root-password-1'
PROTECTED = '/etc/passwd /etc/shadow /etc/group /etc/rc /etc/inittab /etc/hostname /root/secret /etc/private.conf'


def _passwd(vm, user, password):
    m = vm.mark()
    vm.send('passwd %s\r' % user)
    vm.expect(r'New password: ', 10, mark=m)
    vm.send(password + '\r')
    vm.expect(r'Retype new password: ', 10, mark=m)
    vm.send(password + '\r')
    vm.expect(r'password updated successfully', 30, mark=m)


def _as_bob(vm):
    m = vm.mark()
    vm.send('su - bob\r')
    vm.expect(r'\$ ', 10, mark=m, what="bob's prompt")


def _back_to_root(vm):
    m = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=m, what="root's prompt")


def _try(vm, command):
    """Run a command that should fail. A system with administrators asks for one first: give a wrong password."""
    m = vm.mark()
    vm.send(command + '; echo @@"$?"@@\r')
    seen = vm.expect(r'@@(\d+)@@\r?\n|Administrator: ', 15, mark=m, what="the end of %r" % command)
    if seen.group(1) is None:
        vm.send('\r')                                   # no name: oneself
        vm.expect(r'assword: ', 10, mark=m)
        vm.send('not-the-password\r')
        seen = vm.expect(r'@@(\d+)@@\r?\n', 30, mark=m, what="the end of %r" % command)
    return int(seen.group(1)), vm.since(m)


def _refused(vm, commands):
    """Each command must fail; all failures of the check itself are collected and reported together."""
    done = []
    for command in commands:
        status, out = _try(vm, command)
        if status == 0:
            done.append('%r succeeded: %s' % (command, out.strip()[:80]))
    check(not done, "an ordinary user could:\n" + "\n".join(done))


def _state(vm):
    return vm.out('cat %s; ls -l /etc /root' % PROTECTED)


def test_setup(vm):
    vm.out('useradd bob')
    _passwd(vm, 'bob', BOB)
    _passwd(vm, 'root', ROOT)
    vm.out('echo top-secret > /root/secret; echo key=hunter2 > /etc/private.conf; chmod 600 /etc/private.conf')


test_setup.timeout = 90


def test_cannot_read_secrets(vm):
    _as_bob(vm)
    try:
        _refused(vm, ('cat /etc/shadow', 'cat /root/secret', 'cat /etc/private.conf', 'ls /root',
                      'cp /etc/shadow /home/bob/copy', 'cat /etc/settings.conf'))
    finally:
        _back_to_root(vm)


def test_cannot_change_system_files(vm):
    before = _state(vm)
    _as_bob(vm)
    try:
        _refused(vm, ('echo x >> /etc/passwd', 'echo x > /etc/shadow', 'echo x > /etc/rc', 'echo x >> /etc/inittab',
                      'echo x > /etc/hostname', 'echo x > /etc/new-file', 'echo x > /root/new-file', 'mkdir /etc/evil',
                      'rm /etc/shadow', 'rm /root/secret', 'mv /etc/rc /home/bob/rc', 'chmod 666 /etc/shadow',
                      'chmod 777 /etc', 'chown bob /etc/shadow'))
    finally:
        _back_to_root(vm)
    check_eq(_state(vm), before, "the protected files after bob's attempts")


def test_cannot_administer(vm):
    accounts = vm.out('cat /etc/passwd /etc/shadow')
    _as_bob(vm)
    try:
        _refused(vm, ('useradd eve', 'userdel root', 'passwd root', 'date -s "2030-01-01 00:00:00"', 'reboot', 'poweroff',
                      'service stop sshd', 'service stop timesync', 'kpanic now', 'kill 1', 'kill 2'))
        check_eq(vm.out('whoami').strip(), 'bob', "still bob, and the machine still runs")
    finally:
        _back_to_root(vm)
    check_eq(vm.out('cat /etc/passwd /etc/shadow'), accounts, "the accounts after bob's attempts")


test_cannot_administer.timeout = 90


def test_su_needs_the_right_password(vm):
    _as_bob(vm)
    try:
        m = vm.mark()
        vm.send('su\r')
        vm.expect(r'Password: ', 10, mark=m)
        vm.send('not-the-password\r')
        vm.expect(r'su: Authentication failure', 30, mark=m)
        vm.expect(r'\$ ', 10, mark=m, what="bob's prompt again")
        check_eq(vm.out('whoami').strip(), 'bob', "who we are after a wrong password")
    finally:
        _back_to_root(vm)


def test_owns_his_own_files(vm):
    """The limits must not make the account useless."""
    _as_bob(vm)
    try:
        vm.out('echo mine > /home/bob/f; cat /home/bob/f')
        check_eq(vm.out('cat /home/bob/f').strip(), 'mine', "bob's own file")
        vm.out('rm /home/bob/f')
        check_eq(vm.sh('cat /etc/passwd')[0], 0, "the account list is readable")
    finally:
        _back_to_root(vm)


def test_installed_apps_fit_beside_every_system_program(vm):
    """The sandbox's app table holds the whole system image, the largest being a test image, and apps installed on
    top of it: an app that gets no slot would be refused every permission (sdk/kernel/sandbox_core.c)."""
    ids = ['room-%d' % i for i in range(1, 7)]
    try:
        for app in ids:
            st, out = vm.sh('sandbox install sandboxdemo %s' % app)
            if 'cannot install sandboxdemo' in out and app == ids[0]:
                raise Skip("this image has no Sandbox Demo app (build with SANDBOX_DEMO=1)")
            check_eq(st, 0, "install of %s: %s" % (app, out.strip()))
            st, out = vm.sh('sandbox allow %s documents' % app)
            check_eq(st, 0, "a permission for %s: %s" % (app, out.strip()))
        check('no room in the app table' not in vm.out('dmesg'), "a program got no slot in the app table")
    finally:
        for app in ids:
            vm.sh('sandbox purge %s' % app, ok=True)
            vm.sh('sandbox forget %s' % app, ok=True)
            vm.sh('rm -r /data/apps/%s' % app, ok=True)
