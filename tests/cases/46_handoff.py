"""Handing data from one app to another (docs/apps/handoff.md) and the contacts permission.

The package rust/pkg-samples/handoff-pkg sends to itself and writes what happens to the file "log" in its data
folder. The test app `sample` stands for a system app as the sender; only an image built with TESTS=1 has it."""
import os
import subprocess
import time

from c3test import *
from c3test.links import plant

BOOT = False                    # the setup boots the machine itself, after building the package

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DATA = '/root/.appdata/handoff-pkg'


def _log(vm):
    return vm.sh('cat %s/log' % DATA)[1]


def _said(vm, line, times=1):
    wait_for(lambda: _log(vm).count(line) >= times, 8, step=0.3, what="%r in the app's log" % line)


def _app(vm):
    w = vm.launch('handoff-pkg', 'Handoff Test')
    vm.wait_text('Contacts', w, timeout=15)
    return w


def test_setup(vm):
    build = os.path.dirname(os.path.abspath(vm.kernel))
    r = subprocess.run(['make', 'SOC=' + vm.arch.SOC, 'BUILD=' + build, 'TEST=1', 'pkg', 'APP=handoff-pkg'], cwd=ROOT,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    check(r.returncode == 0, "the package did not build:\n%s" % r.stdout[-3000:])
    with open(os.path.join(build, 'pkgs', 'handoff-pkg.c3pkg'), 'rb') as f:
        package = f.read()
    vm.boot(fresh_disk=True, timeout=90)
    plant(vm, '/data/inbox', {}, files={'h.c3pkg': package})
    vm.sign_in()
    vm.out('pkg install /data/inbox/h.c3pkg', 40)
    vm.out('mkdir -p %s && printf old > %s/writable' % (DATA, DATA))


test_setup.timeout = 600


def test_refused_without_a_click_or_with_a_bad_description(vm):
    w = _app(vm)
    for line in ('no-click Err(Refused)', 'bad-type Err(Invalid)', 'empty Err(Invalid)', 'too-large Err(TooLarge)',
                 'bad-target Err(Invalid)', 'writable Err(Refused)', 'take Nothing'):
        _said(vm, line)
    vm.click_text('Send unknown', w)
    _said(vm, 'send-unknown Err(Nothing)')


def test_a_sandboxed_sender_sees_the_sheet_and_may_cancel(vm):
    w = vm.window(title='Handoff Test')
    vm.click_text('Send data', w)
    _said(vm, 'send-data Ok(())')
    time.sleep(1)
    check('took' not in _log(vm), "delivered before the sheet was answered")
    vm.key('esc')
    time.sleep(1)
    check('took' not in _log(vm), "delivered although the sheet was cancelled")


def test_confirmed_data_arrives_once(vm):
    w = vm.window(title='Handoff Test')
    vm.click_text('Send data', w)
    _said(vm, 'send-data Ok(())', 2)
    time.sleep(1)
    vm.key('ret')
    _said(vm, 'took open text/x-handoff from handoff-pkg data hello')
    check_eq(_log(vm).count('took'), 1, "items taken")


def test_a_descriptor_arrives_read_only(vm):
    w = vm.window(title='Handoff Test')
    vm.click_text('Send file', w)
    _said(vm, 'send-file Ok(())')
    time.sleep(1)
    vm.key('ret')
    _said(vm, 'took add text/x-handoff from handoff-pkg file from a file')


def test_contacts_are_read_only_and_only_with_the_permission(vm):
    w = vm.window(title='Handoff Test')
    vm.out('mkdir -p /root/.appdata/contacts && printf card > /root/.appdata/contacts/1.vcf')
    vm.out('sandbox deny handoff-pkg contacts root')
    vm.click_text('Contacts', w)
    _said(vm, 'contacts refused')
    vm.out('sandbox allow handoff-pkg contacts root')
    vm.click_text('Contacts', w)
    _said(vm, 'contacts read card')
    _said(vm, 'contacts written=false appdata-listed=false', 2)


def test_a_system_app_hands_over_without_a_sheet_and_starts_the_target(vm):
    # amd64 has no /system/apps to list: there the app is taken to be in the image
    status, apps = vm.sh('ls /system/apps')
    if status == 0 and 'sample' not in apps.split():
        raise Skip("the test app `sample` is in an image built with TESTS=1")
    vm.close_all_windows()
    w = vm.launch('sample', 'Sample')
    vm.click_text('Hand off', w, timeout=15)
    _said(vm, 'took open text/x-handoff from sample data sample')


def _as_desktop_user(vm, cmd):
    """Run a command of the serial shell as the signed-in user: an item waits for the app of the sender's user,
    and Calendar is started for the desktop's."""
    for line in ('su %s' % vm.desktop_user, cmd, 'exit'):
        mark = vm.mark()
        vm.send(line + '\r')
        vm.expect(r'[#$] ', 10, mark=mark, what="the shell after %r" % line)


def _send(vm, button, times=1):
    """Click a button of the test package, which the desktop's user runs, and confirm the system's sheet."""
    log = 'cat /home/%s/.appdata/handoff-pkg/log' % vm.desktop_user
    vm.click_text(button, vm.window(title='Handoff Test'))
    wait_for(lambda: vm.sh(log)[1].count('%s Ok(())' % button.lower().replace(' ', '-')) >= times, 8,
             step=0.3, what="%r to be taken over" % button)
    time.sleep(1)
    vm.key('ret')


def test_calendar_takes_events_from_another_app(vm):
    stored = 'cat /home/%s/.appdata/calendar/calendars/*.ics' % vm.desktop_user
    vm.close_all_windows()
    _as_desktop_user(vm, 'handoff-pkg &')
    vm.wait_text('Send event', vm.wait_window('Handoff Test'), timeout=15)
    _send(vm, 'Send event')                                       # starts Calendar, which takes it at start
    editor = vm.wait_window('New event', timeout=15)
    vm.wait_text('Standup', editor)
    vm.screendump('handoff-new-event')
    vm.key('esc')
    vm.wait_no_window(title='New event', timeout=6)
    check('Standup' not in vm.sh(stored)[1], "stored without Save")
    vm.click(*vm.window(title='Calendar').minimize)
    time.sleep(1)
    _send(vm, 'Send invite')                                      # Calendar is running: window event 22
    vm.wait_text('Add "Review"?', timeout=10)
    time.sleep(.6)
    for theme, dark in (('light', 0), ('dark', 1)):
        vm.sh('settings set ui.dark %d' % dark)
        time.sleep(2)
        vm.screendump('handoff-invite-%s' % theme)
    vm.sh('settings set ui.dark 0')
    time.sleep(2)
    vm.click_text('Add', nth=-1)
    wait_for(lambda: 'UID:review@test' in vm.sh(stored)[1], 8, what="the invitation to be stored")
    vm.click(*vm.window(title='Calendar').minimize)
    time.sleep(1)
    _send(vm, 'Send invite', 2)
    vm.wait_text('Already in the calendar', timeout=10)
    check_eq(vm.sh(stored)[1].count('UID:review@test'), 1, "stored events")
    vm.close_all_windows()
