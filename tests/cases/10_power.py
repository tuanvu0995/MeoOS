"""Shutting down, restarting and losing power.

A normal power-off or restart must lose nothing, not even a setting changed a moment before. A power cut in
the middle of writes (QEMU is killed) may lose only what was not finished: the system must boot again without
re-formatting the disk, every write that had completed must be intact, and a file that was being replaced must
hold its old or its new content, never a mixture.

Status: all tests run and pass (with 4 power cuts in the last full runs; the soak length has not been run).

  C3_POWERCUT_ROUNDS=8      how many power cuts test_power_cuts_during_writes does (use 100 or more for a real
                            check; each takes about 5 to 10 seconds)
  C3_POWERCUT_SEED=1        seed of the random moments at which the power is cut
"""
import os
import random
import re
import time
from c3test import *

BOOT = False            # this file starts, stops and kills the machine itself
DIR = '/root/pc'


def _boot(vm, fresh=False):
    m = vm.mark()
    vm.boot(fresh_disk=fresh, timeout=90)
    return vm.since(m)


def _accent(vm):
    return int(vm.out('settings get ui.accent').strip())


def test_poweroff_keeps_files_and_fresh_settings(vm):
    log = _boot(vm, fresh=True)
    vm.out('mkdir -p %s; echo before-off > %s/a.txt' % (DIR, DIR))
    m = vm.mark()
    vm.send('settings set ui.accent 3; echo last-word > %s/b.txt; poweroff\r' % DIR)    # no pause before the power-off
    vm.wait_off(30)
    check_in('[power] shutting down', vm.since(m), "console output of poweroff")
    log = _boot(vm)
    check('formatting' not in log, "the disk was formatted again after a normal power-off")
    check_eq(vm.out('cat %s/a.txt %s/b.txt' % (DIR, DIR)), 'before-off\nlast-word\n', "files after a power-off")
    check_eq(_accent(vm), 3, "a setting changed right before the power-off")
    check_in('reset reason: power-on', log, "boot log after a power-off")


test_poweroff_keeps_files_and_fresh_settings.timeout = 120


def test_reboot_keeps_fresh_settings(vm):
    m = vm.mark()
    vm.send('settings set ui.accent 5; echo again > %s/c.txt; reboot\r' % DIR)
    vm.expect(r'meoos login: ', 60, mark=m, what="the login prompt after reboot")
    check('formatting' not in vm.since(m), "the disk was formatted again after a reboot")
    vm.login()
    check_eq(vm.out('cat %s/c.txt' % DIR), 'again\n', "file written right before the reboot")
    check_eq(_accent(vm), 5, "a setting changed right before the reboot")


test_reboot_keeps_fresh_settings.timeout = 120


def test_power_menu_shutdown_keeps_fresh_settings(vm):
    """Shut down in the power menu of the bar, right after a setting was changed."""
    if not vm.alive():                                   # run on its own, not after the tests above
        _boot(vm, fresh=True)
    vm.need_hooks()
    vm.out('settings set ui.accent 2')
    vm.out('true')
    vm.open_power_menu()
    t = vm.wait_text('Shut down')
    vm.sh('settings set ui.accent 6')                    # changed a moment before the click
    vm.click(*t.center)
    vm.wait_off(30)
    _boot(vm)
    check_eq(_accent(vm), 6, "a setting changed right before Shut down in the power menu")


test_power_menu_shutdown_keeps_fresh_settings.timeout = 120


def test_poweroff_while_settings_are_being_saved(vm):
    """settingsd writes a change about 0.3 s after it was made. A power-off that
    arrives while that write is under way must wait for it (settings_flush), not close the filesystem under
    it. The delays put the power-off before, into and after the start of the delayed write."""
    value = 0
    for delay in (0.25, 0.3, 0.33, 0.36, 0.4, 0.5):
        value = value % 6 + 1
        m = vm.mark()
        vm.send('settings set ui.accent %d; sleep %s; poweroff\r' % (value, delay))
        vm.wait_off(30)
        log = _boot(vm)
        check('formatting' not in log, "the disk was formatted again")
        check_eq(_accent(vm), value, "ui.accent after a power-off %s s after the change" % delay)
        check(vm.sh('test -e /etc/settings.conf.new')[0] != 0, "the temporary settings file was left behind")


test_poweroff_while_settings_are_being_saved.timeout = 240


def test_two_shutdowns_at_once(vm):
    """A second request while the first one runs must neither run the steps again nor return."""
    m = vm.mark()
    vm.send('settings set ui.accent 4; reboot & reboot\r')
    vm.expect(r'meoos login: ', 60, mark=m, what="the login prompt after two reboots at once")
    log = vm.since(m)
    check_eq(log.count('[power] restarting'), 1, "number of times the shutdown steps ran")
    check('formatting' not in log, "the disk was formatted again")
    vm.login()
    check_eq(_accent(vm), 4, "a setting changed right before two reboots at once")


test_two_shutdowns_at_once.timeout = 120


def _payload(i):
    return 'item-%d-' % i + 'abcdefghij' * 6


# The loop in the guest, as a script (a typed line is limited to 255 characters). $1: the last pass done so far.
SCRIPT = DIR + '/work.sh'
SCRIPT_LINES = (
    'i=$1',
    'while true; do',
    'i=$((i+1))',
    'echo item-$i-' + 'abcdefghij' * 6 + ' > ' + DIR + '/new$i',
    'echo ver-$i > ' + DIR + '/same',
    'cp ' + DIR + '/blob ' + DIR + '/copy',
    'settings set ui.accent $((i%7))',
    'sync',                                              # the marker promises that the pass is on the disk
    'echo "W-$i-"',
    'rm -f ' + DIR + '/new$((i-4))',                     # after the marker: it removes only what is older than it
    'done',
)


def _write_script(vm):
    vm.out('rm -f %s' % SCRIPT)
    for line in SCRIPT_LINES:
        vm.out("echo '%s' >> %s" % (line, SCRIPT))
    check_eq(vm.out('cat %s' % SCRIPT), '\n'.join(SCRIPT_LINES) + '\n', "the workload script as stored")


def _check_after_cut(vm, log, done, first, rounds_done):
    """State after a power cut. done: number of the last loop pass whose end was seen on the console."""
    where = "after power cut %d (last finished pass %d)" % (rounds_done, done)
    check('formatting' not in log, "%s: the filesystem was not recognised and the disk was FORMATTED: everything is lost" % where)
    check(re.search(r'(senfs|littlefs) mounted', log), "%s: the file system was not mounted" % where)
    names = vm.out('ls %s' % DIR, timeout=30).split()
    check_eq(vm.out('cat %s' % SCRIPT), '\n'.join(SCRIPT_LINES) + '\n', "%s: a file that is only read (the script)" % where)
    # finished passes: their files are complete (passes older than done-4 were deleted again by the loop)
    # (the pass under way may already have removed the fourth newest file before it printed its number)
    for i in range(max(first, done - 2), done + 1):
        check('new%d' % i in names, "%s: the file of finished pass %d is gone" % (where, i))
        check_eq(vm.out('cat %s/new%d' % (DIR, i)), _payload(i) + '\n', "%s: content of the file of finished pass %d" % (where, i))
    # the pass that was cut: its file is absent, empty (created, not yet written) or complete
    for i in (done + 1, done + 2):
        if 'new%d' % i in names:
            got = vm.out('cat %s/new%d' % (DIR, i))
            check(got in ('', _payload(i) + '\n'), "%s: the file of unfinished pass %d is half written: %r" % (where, i, got))
    # a file that is replaced in every pass holds one whole version, the last finished one or the next
    same = vm.out('cat %s/same' % DIR)
    check(same in ('ver-%d\n' % done, 'ver-%d\n' % (done + 1)) or (done < first and same == 'ver-0\n'),
          "%s: the replaced file holds %r, expected ver-%d or ver-%d" % (where, same, done, done + 1))
    size = int(vm.out('wc -c %s/blob' % DIR).split()[0])
    check_eq(size, 20000, "%s: size of a file that is only read" % where)
    if 'copy' in names:
        csize = int(vm.out('wc -c %s/copy' % DIR).split()[0])
        check(csize in (0, 20000), "%s: the copy is half written (%d of 20000 bytes)" % (where, csize))
        if csize:
            check_eq(vm.out('sha256sum %s/copy' % DIR, timeout=60).split()[0], vm.out('sha256sum %s/blob' % DIR, timeout=60).split()[0],
                     "%s: checksum of the copy" % where)
    # settings: the file parses and the value is one the loop wrote
    conf = vm.sh('cat /etc/settings.conf')[1]
    for line in conf.split('\n'):
        check(line == '' or re.match(r'^[a-z0-9_.]+=[^\n]*$', line), "%s: damaged line in /etc/settings.conf: %r\n%s" % (where, line, conf))
    check(conf == '' or conf.endswith('\n'), "%s: /etc/settings.conf is cut off:\n%r" % (where, conf))
    acc = _accent(vm)
    check(0 <= acc <= 6, "%s: ui.accent is %d" % (where, acc))
    # the accounts are still there and the filesystem takes new writes
    check_in('uid=0', vm.out('id root'), "%s: the root account" % where)
    check_eq(vm.out('echo probe-%d > %s/probe; cat %s/probe' % (rounds_done, DIR, DIR)), 'probe-%d\n' % rounds_done, "%s: a new write" % where)
    out = vm.out('dmesg')
    check('corrupt' not in out.lower(), "%s: the kernel log reports corruption:\n%s" % (where, out[-600:]))


def test_power_cuts_during_writes(vm):
    rounds = int(os.environ.get('C3_POWERCUT_ROUNDS', '8'))
    rng = random.Random(int(os.environ.get('C3_POWERCUT_SEED', '1')))
    _boot(vm, fresh=True)
    vm.out('mkdir -p %s; echo ver-0 > %s/same' % (DIR, DIR))
    # a 20000-byte file: one 100-byte line, ten of them, ten of those, and that twice
    vm.out('cd %s; echo %s > l; cat l l l l l l l l l l > k; cat k k k k k k k k k k > m; cat m m > blob; rm l k m; cd /root' % (DIR, 'x' * 99), timeout=60)
    check_eq(int(vm.out('wc -c %s/blob' % DIR).split()[0]), 20000, "size of the test file")
    _write_script(vm)
    vm.out('settings set ui.accent 1; sleep 1')         # a settings file exists before the first cut
    vm.out('sync')                                      # the test files are there for every cut
    done = 0
    failures = []
    for r in range(1, rounds + 1):
        first = done + 1
        m = vm.mark()
        vm.send('sh %s %d\r' % (SCRIPT, done))
        delay = rng.uniform(0.15, 2.5)
        time.sleep(delay)
        vm.power_cut()
        # read after the cut: a pass can be shorter than the time between looking and cutting, so only the whole
        # output says which pass was the last to end. The console waits for each byte to leave, so the guest
        # cannot be further than one pass beyond it.
        seen = [int(x) for x in re.findall(r'W-(\d+)-\r?\n', vm.since(m))]
        if seen:
            done = seen[-1]
        log = _boot(vm)
        try:
            _check_after_cut(vm, log, done, first if seen else done + 1, r)
        except TestFailure as e:
            failures.append(str(e))
            vm.note("FAILED " + str(e).split('\n')[0])
            if 'FORMATTED' in str(e) or not vm.alive():
                break
            vm.sh('mkdir -p %s; echo ver-%d > %s/same' % (DIR, done, DIR))      # go on with the next cut
        # the unfinished pass may have left files: the next round starts after them
        done += 2
        vm.sh('echo ver-%d > %s/same' % (done, DIR))
    vm.note("%d power cuts in the middle of writes, %d left a wrong state" % (r, len(failures)))
    check(not failures, "%d of %d power cuts left a wrong state; first: %s" % (len(failures), r, failures[0] if failures else ''))


test_power_cuts_during_writes.timeout = 120 + 25 * int(os.environ.get('C3_POWERCUT_ROUNDS', '8'))


def test_system_is_whole_after_the_power_cuts(vm):
    if not vm.alive():
        _boot(vm)
    vm.out('rm -r %s' % DIR, timeout=60)
    m = vm.mark()
    vm.send('reboot\r')
    vm.expect(r'meoos login: ', 60, mark=m, what="the login prompt after reboot")
    check('formatting' not in vm.since(m), "the disk was formatted again")
    vm.login()
    check(DIR.split('/')[-1] not in vm.out('ls /root').split(), "a deleted directory came back")
    check(vm.sh('test -e /etc/settings.conf.new')[0] != 0, "a temporary settings file was left behind")
    for name in ('passwd', 'inittab', 'settings.conf'):
        check_eq(vm.sh('test -s /etc/%s' % name)[0], 0, "/etc/%s is missing or empty" % name)
