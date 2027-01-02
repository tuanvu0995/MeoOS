"""Reliability: what the boot log says about the watchdog and the reset reason, and the crash record that must be
reported once after a kernel fault (docs/system/reliability.md)."""
import os
import re
from c3test import *


def _boot_log(vm, mark=0):
    return vm.since(mark)


def _proc_reset(vm):
    return dict(l.split(': ', 1) for l in vm.out('cat /proc/reset').strip().split('\n') if ': ' in l and not l.startswith('note'))


def test_clean_boot_reports_no_crash(vm):
    log = _boot_log(vm)
    check_in('[boot] reset reason: power-on', log, "boot log of a machine that was just switched on")
    check('[crash] record from the previous run' not in log, "a clean boot reports a crash record")
    r = _proc_reset(vm)
    check_eq(r['reason'], 'poweron', "/proc/reset reason")
    check_eq(r['crash'], 'none', "/proc/reset crash")


def test_watchdog_line_says_what_is_true(vm):
    """The machine of the tests has no hardware watchdog: the boot log must say so and must not claim that one
    is armed. (On a machine with a watchdog the architecture file sets HAS_WATCHDOG and 'armed' is required.)"""
    wait_for(lambda: '[wdt]' in vm.out('dmesg') or '[wdt]' in _boot_log(vm), 10, what="the watchdog line of the boot log")
    log = _boot_log(vm) + vm.out('dmesg')
    armed = int(re.search(r'armed: (\d)', vm.out('cat /proc/watchdog')).group(1))
    if getattr(vm.arch, 'HAS_WATCHDOG', False):
        check_in('hardware watchdog armed', log, "boot log")
        check_eq(armed, 1, "/proc/watchdog armed")
    else:
        check('hardware watchdog armed' not in log, "the boot log claims a hardware watchdog is armed, but this machine has none")
        check_in('no hardware watchdog on this machine', log, "boot log")
        check_eq(armed, 0, "/proc/watchdog armed")


def test_task_fault_is_survived_and_logged(vm):
    m = vm.mark()
    vm.sh('crash')
    vm.expect(r'task killed, kernel keeps running', 5, mark=m)
    check_eq(vm.out('echo alive'), 'alive\n')


def test_crash_note_is_recorded(vm):
    vm.need_hooks()
    vm.out('tnote demo-service "ended 5 times in a row"')
    out = vm.out('cat /proc/reset')
    m = re.search(r'^note: (\d+) (\d+) demo-service: ended 5 times in a row$', out, re.M)
    check(m, "/proc/reset has no note line for the reported death:\n%s" % out)
    check(int(m.group(1)) > 0, "the note has no uptime")
    check_in('[crash] demo-service: ended 5 times in a row', vm.out('dmesg'), "kernel log")
    for i in range(12):                                  # only the newest ones are kept
        vm.out('tnote svc%d again' % i)
    notes = re.findall(r'^note: \d+ \d+ (\S+):', vm.out('cat /proc/reset'), re.M)
    check_eq(notes, ['svc%d' % i for i in range(4, 12)], "notes kept after 13 reports")
    wait_for(lambda: 'svc11: again' in vm.out('logread | tail -n 40', timeout=30), 15, what="the note to reach /var/log/messages")


def test_kernel_fault_is_reported_once_after_the_reset(vm):
    """A fault in the kernel resets the machine. The next boot must print the saved record and show it in
    /proc/reset; the boot after that must not show it again."""
    m = vm.mark()
    vm.send('kpanic now\r')
    vm.expect(r'meoos login: ', 60, mark=m, what="the login prompt after the kernel fault (the machine resets itself)")
    log = vm.since(m)
    check_in('fault in the kernel', log, "console output of the fault")
    check_in('[boot] reset reason: software reset', log, "boot log after the reset")
    rec = re.search(r'\[crash\] record from the previous run: KERNEL fault, task \d+ \((\S+)\)[^\n]*pc=0x[0-9a-f]+', log)
    check(rec, "the boot after a kernel fault did not report the crash record:\n%s" % log[-1500:])
    vm.login()
    r = _proc_reset(vm)
    check_eq(r['reason'], 'software', "/proc/reset reason after the fault")
    check(r['crash'].startswith('kernel '), "/proc/reset crash after the fault: %r" % r['crash'])
    wait_for(lambda: 'record from the previous run' in vm.out('logread | grep "previous run"', timeout=30) if vm.sh('true')[0] == 0 else False,
             20, what="the crash record to reach /var/log/messages")
    m = vm.mark()
    vm.send('reboot\r')
    vm.expect(r'meoos login: ', 40, mark=m, what="the login prompt after reboot")
    log = vm.since(m)
    check('[crash] record from the previous run' not in log, "the crash record was reported a second time")
    vm.login()
    r = _proc_reset(vm)
    check_eq(r['crash'], 'none', "/proc/reset crash on the boot after the report")
    check_eq(r['reason'], 'software', "/proc/reset reason after 'reboot'")


test_kernel_fault_is_reported_once_after_the_reset.timeout = 180
if os.environ.get('ARCH') == 'amd64':
    test_kernel_fault_is_reported_once_after_the_reset.known_bug = "AMD-1"


def test_power_cycle_reports_no_crash(vm):
    """Switching the machine off and on is a power-on: nothing left in memory may be taken for a crash record."""
    vm.sh('crash')
    vm.power_cut()
    m = vm.mark()
    vm.boot_again()
    log = vm.since(m)
    check_in('[boot] reset reason: power-on', log, "boot log after a power cycle")
    check_eq(_proc_reset(vm)['crash'], 'none', "/proc/reset crash after a power cycle")
