"""Boot to a usable system: console, login, services, display."""
import re
from c3test import *
from c3test.vm import cores, load_arch


def test_every_core_came_up(vm):
    if load_arch().UNAME[0] != 'amd64':
        raise Skip('the count is checked on amd64')
    want = min(cores(), 12)                             # what soc/qemu-pc/soc.mk lets the kernel use
    seen = set(re.findall(r'\[smp\] cpu (\d+) online', vm.since(0)))
    check_eq(len(seen) + 1, want, "cores running (the boot core and every '[smp] cpu N online')")


def test_boot_messages(vm):
    log = vm.since(0)
    check(re.search(r'(senfs|littlefs) mounted on /', log), "the disk's file system was not mounted")
    check_in('meoos login:', log, "boot log")
    check(re.search(r'\[gui\] \d+x\d+ display, 2 input device', log), "the display server did not report a display and two input devices")
    for bad in ('EXCEPTION', 'panic', 'PANIC', 'out of memory', 'cannot start'):
        check(bad not in log, "boot log contains %r" % bad)


def test_fresh_disk_is_formatted(vm):
    check(re.search(r'formatting|no filesystem', vm.since(0)), "an empty disk should be formatted on first boot")
    out = vm.out('mount')
    check_in('/', out, "mount")
    out = vm.out('ls /')
    for d in ('etc', 'root', 'home', 'var'):
        check_in(d, out, "ls /")


def test_login_as_root(vm):
    check_eq(vm.out('whoami'), 'root\n', "whoami")
    check_in('uid=0(root)', vm.out('id'), "id")
    check_eq(vm.out('pwd'), '/root\n', "home directory")


def test_services_running(vm):
    names = set(vm.tasks().values())
    for s in ('init', 'gui', 'settingsd', 'syslogd', 'timesync'):     # cron jobs are run by init
        check(s in names, "service %s is not running (tasks: %s)" % (s, sorted(names)))


def test_uname_and_version(vm):
    out = vm.out('uname -a')
    for name in vm.arch.UNAME:
        check_in(name, out, "uname -a")
    check(vm.out('cat /proc/version').strip(), "/proc/version is empty")


def test_memory_sane(vm):
    m = vm.meminfo()
    check(m['MemTotal'] > 64 * 1024, "MemTotal too small: %s" % m)
    check(m['MemUsed'] < 32 * 1024, "an idle system uses more than 32 MB: %s" % m)
    check(m['MemFree'] + m['MemUsed'] <= m['MemTotal'] + 1, "meminfo does not add up: %s" % m)


def test_display_is_up(vm):
    img = vm.screendump()
    check_eq((img.w, img.h), (800, 600), "screen size")
    wins, info = vm.wininfo()
    check_eq(wins, [], "windows right after boot")
    check(img.colors(0, 0, img.w, info['bar']) >= 3, "the top bar is blank")
    # the desktop is one flat color (docs/ui/design-system.md); a black screen there means it was never painted
    corner = (img.w - 40, img.h - 40, 32, 32)
    check_eq(img.colors(*corner, step=4), 1, "colors in a corner of the empty desktop")
    check(any(img.crop_bytes(*corner)), "the desktop is black")


def test_second_boot_keeps_the_filesystem(vm):
    vm.out('echo marker > /root/boot-marker')
    m = vm.mark()
    vm.reboot()
    log = vm.since(m)
    check('formatting' not in log, "the disk was formatted again on the second boot")
    check_eq(vm.out('cat /root/boot-marker'), 'marker\n', "file written before the reboot")
