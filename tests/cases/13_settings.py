"""The settings store: key length, a full table, and what survives a restart.

Status: NOT YET RUN (no image has had the change it needs). Depends on the change that allows keys of up to
43 characters and refuses longer ones (SETTINGS_KEY_MAX in sdk/include/settings.h); on an image without it the
tests are skipped. Uses the `settings` command only, so it also runs against a normal build.

A full table is 64 entries. A line of /etc/settings.conf is at most 43 (key) + 1 + 47 (value) + 1 bytes.
"""
import re
from c3test import *

KEY43 = 'notify.mute.' + 'a' * 31                   # the longest key in real use: 12 + 31 characters
KEY44 = KEY43 + 'b'
TABLE = 64


def _key(i):
    return 't.%d.' % i + 'k' * 38                   # i has two digits: 43 characters


def _val(i, tag='v'):
    return '%s%d.' % (tag, i) + 'x' * 43            # 47 characters, the longest string value


def _conf(vm):
    return vm.sh('cat /etc/settings.conf')[1]


def _reboot(vm, before=''):
    m = vm.mark()
    vm.send(before + 'reboot\r')
    vm.expect(r'meoos login: ', 90, mark=m, what="the login prompt after reboot")
    check('formatting' not in vm.since(m), "the disk was formatted again")
    vm.login()


def test_long_keys_are_supported_here(vm):
    check_eq(len(KEY43), 43, "test setup")
    st, out = vm.sh('settings set %s 1' % KEY44)
    if 'key too long' not in out:
        vm.sh('settings reset')
        raise Skip("this image does not have the 43-character key limit yet (no 'key too long' answer)")
    vm.keylimit = True


def test_key_of_43_characters_survives_a_reboot(vm):
    if not getattr(vm, 'keylimit', False):
        raise Skip("needs the 43-character key limit")
    vm.out('settings set %s 1' % KEY43)
    check_eq(vm.out('settings get %s' % KEY43).strip(), '1', "the value right after setting it")
    _reboot(vm)
    check_eq(vm.out('settings get %s' % KEY43).strip(), '1', "a 43-character key after a reboot")
    check_in(KEY43 + '=1\n', _conf(vm), "/etc/settings.conf")


test_key_of_43_characters_survives_a_reboot.timeout = 150


def test_key_of_44_characters_is_refused_and_changes_nothing(vm):
    if not getattr(vm, 'keylimit', False):
        raise Skip("needs the 43-character key limit")
    vm.out('sleep 1')
    before_conf, before_list = _conf(vm), vm.out('settings list')
    for value in ('1', 'text'):
        st, out = vm.sh('settings set %s %s' % (KEY44, value))
        check(st != 0, "settings set with a 44-character key reported success")
        check_in('key too long (at most 43 characters)', out, "the error for a 44-character key")
    vm.out('sleep 1')                                # longer than the delayed save
    check_eq(vm.out('settings list'), before_list, "the list of settings after the refused writes")
    check_eq(_conf(vm), before_conf, "/etc/settings.conf after the refused writes")
    check(KEY44 not in _conf(vm) and (KEY43 + 'b') not in vm.out('settings list'), "the refused key was stored")
    check_eq(vm.out('settings get %s' % KEY43).strip(), '1', "the 43-character key next to it (a cut key would have overwritten it)")


def test_full_table_survives_a_reboot(vm):
    if not getattr(vm, 'keylimit', False):
        raise Skip("needs the 43-character key limit")
    vm.out('i=10; while [ $i -lt 90 ]; do settings set t.$i.%s v$i.%s; i=$((i+1)); done; true' % ('k' * 38, 'x' * 43), timeout=120)
    vm.out('sleep 1')
    conf = _conf(vm)
    lines = [l for l in conf.split('\n') if l]
    mine = [int(m.group(1)) for m in (re.match(r't\.(\d\d)\.k{38}=', l) for l in lines) if m]
    check_eq(len(lines), TABLE, "entries in /etc/settings.conf with the table full (80 were offered)")
    check(len(mine) >= 40, "only %d of the test entries fit in the table" % len(mine))
    for i in mine:
        check_in('%s=%s\n' % (_key(i), _val(i)), conf, "entry %d in the file" % i)
    vm.full = mine
    _reboot(vm)
    conf2 = _conf(vm)
    check_eq(conf2, conf, "/etc/settings.conf after a reboot with a full table")
    for i in (mine[0], mine[len(mine) // 2], mine[-1]):
        check_eq(vm.out('settings get %s' % _key(i)).strip(), _val(i), "entry %d after the reboot" % i)
    check_eq(vm.out('settings get %s' % KEY43).strip(), '1', "the 43-character key in a full table")


test_full_table_survives_a_reboot.timeout = 300


def test_full_table_changed_right_before_reboot(vm):
    """Every test entry gets a new value and the reboot follows on the same command line: nothing may be lost
    and no entry may keep its old value."""
    mine = getattr(vm, 'full', None)
    if not mine:
        raise Skip("needs the full table of the previous test")
    lo, hi = mine[0], mine[-1] + 1
    _reboot(vm, before='i=%d; while [ $i -lt %d ]; do settings set t.$i.%s w$i.%s; i=$((i+1)); done; ' % (lo, hi, 'k' * 38, 'x' * 43))
    conf = _conf(vm)
    lines = [l for l in conf.split('\n') if l]
    check_eq(len(lines), TABLE, "entries in /etc/settings.conf after the reboot")
    for i in mine:
        check_in('%s=%s\n' % (_key(i), _val(i, 'w')), conf, "the new value of entry %d (changed right before the reboot)" % i)
    check(vm.sh('test -e /etc/settings.conf.new')[0] != 0, "the temporary settings file was left behind")
    vm.sh('settings reset')


test_full_table_changed_right_before_reboot.timeout = 300


def test_the_default_time_zone_is_the_running_one(vm):
    """Until a zone is set, the setting shows what the clock runs on: the content of /etc/timezone."""
    vm.boot(fresh_disk=True, timeout=90)
    check_eq(vm.out('settings get time.zone').strip(), vm.out('cat /etc/timezone').strip(), "time.zone on a fresh disk")


test_the_default_time_zone_is_the_running_one.timeout = 120
