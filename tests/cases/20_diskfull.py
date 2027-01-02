"""A full data partition: writes fail cleanly, the accounts stay whole, the system still starts.

(Replaces the full disk check of the removed security scripts.) The disk is small so that filling it is quick.
There is no quota: any user can fill it (docs/security/security.md), which is why the rest must survive that.
"""
import re
import time
from c3test import *

BOOT = False
BOB = 'bob-password-1'


def _passwd(vm, user, password, want):
    m = vm.mark()
    vm.send('passwd %s\r' % user)
    vm.expect(r'New password: ', 10, mark=m)
    vm.send(password + '\r')
    vm.expect(r'Retype new password: ', 10, mark=m)
    vm.send(password + '\r')
    vm.expect(want, 30, mark=m)


def _free_kb(vm):
    line = [l for l in vm.out('df /').split('\n') if l.strip().endswith('/')][-1]
    return int(line.split()[3])


def test_a_user_fills_the_disk(vm):
    vm.disk_mb = 16
    vm.boot(fresh_disk=True)
    vm.out('useradd bob')
    _passwd(vm, 'bob', BOB, r'updated successfully')
    vm.out('echo keep-me > /root/keep.txt')
    m = vm.mark()
    vm.send('su - bob\r')
    vm.expect(r'\$ ', 10, mark=m)
    # A single endless write does not fill the disk: littlefs drops a file that could not be completed. So many
    # complete files: 500 KB ones until one is refused, then 4 KB ones.
    vm.out('echo %s > s; i=0; while [ $i -lt 6 ]; do cat s s > t; mv t s; i=$((i+1)); done; true' % ('a' * 63), timeout=60)
    vm.out('cp s c; i=0; while [ $i -lt 7 ]; do cat c c > t; mv t c; i=$((i+1)); done; true', timeout=120)
    out = vm.sh('i=0; while cp c big$i; do i=$((i+1)); done', timeout=240)[1]
    check_in('No space', out, "the message when the disk is full")
    vm.sh('i=0; while cp s small$i; do i=$((i+1)); done', timeout=240)
    m = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=m)
    check(_free_kb(vm) < 256, "df still reports %d kB free" % _free_kb(vm))


test_a_user_fills_the_disk.timeout = 600


def test_a_write_that_failed_is_reported_in_the_status(vm):
    """A script must be able to tell that a redirection could not write everything."""
    status, out = vm.sh('cat /dev/zero > /root/more', timeout=60)
    vm.sh('rm -f /root/more')
    check_in('No space', out, "the message")
    check(status != 0, "`cat /dev/zero > file` said %r and ended with status 0" % out.strip()[:80])




def test_accounts_stay_whole_when_full(vm):
    before = vm.out('cat /etc/shadow')
    m = vm.mark()
    vm.send('passwd bob\r')
    vm.expect(r'New password: ', 10, mark=m)
    vm.send('another-password-2\r')
    vm.expect(r'Retype new password: ', 10, mark=m)
    vm.send('another-password-2\r')
    vm.expect(r'# ', 30, mark=m)
    changed = 'updated successfully' in vm.since(m)
    vm.note("passwd on a full disk: %s" % ('the password was changed' if changed else 'refused'))
    after = vm.out('cat /etc/shadow')
    check(re.search(r'^root:', after, re.M) and re.search(r'^bob:\$p5\$\d+\$[0-9a-f]+\$[0-9a-f]{64}$', after, re.M),
          "/etc/shadow is damaged after passwd on a full disk:\n%s" % after)
    if not changed:
        check_eq(after, before, "/etc/shadow after a refused change")
    vm.sh('useradd carol')                               # may fail; a half made account must stay locked
    line = [l for l in vm.out('cat /etc/shadow').split('\n') if l.startswith('carol:')]
    check(line in ([], ['carol:!']), "carol's account on a full disk: %r" % line)


def test_restart_on_a_full_disk(vm):
    vm.sh('settings set ui.accent 3')
    m = vm.mark()
    vm.send('reboot\r')
    vm.expect(r'meoos login: ', 60, mark=m, what="the login prompt after a reboot with a full disk")
    check('formatting' not in vm.since(m), "the disk was formatted: everything was lost")
    vm.login()
    check_eq(vm.out('cat /root/keep.txt').strip(), 'keep-me', "a file written before the disk was full")
    conf = vm.sh('cat /etc/settings.conf')[1]
    check(conf == '' or conf.endswith('\n'), "/etc/settings.conf is cut off: %r" % conf)


test_restart_on_a_full_disk.timeout = 120


def test_deleting_gives_the_space_back(vm):
    # one name at a time, as they were made: all of them at once are more words than a command takes
    vm.sh('cd /home/bob; i=0; while rm big$i; do i=$((i+1)); done; i=0; while rm small$i; do i=$((i+1)); done; rm c s; cd /root', timeout=240)
    check(_free_kb(vm) > 8000, "only %d kB free after deleting the large file" % _free_kb(vm))
    check_eq(vm.sh('echo again > /root/again.txt')[0], 0, "a write after space was freed")
    check_eq(vm.out('cat /root/again.txt').strip(), 'again', "what was written")
