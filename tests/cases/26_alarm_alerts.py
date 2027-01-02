"""Alert alarms on the desktop: the Stop and Snooze buttons and a click on the card, answered with real pointer
input, and what a sign-out and a sign-in do to an alarm that rings (docs/system/alarms.md, "Alert alarms").

The alarm table follows the session, so the alarms are set as the signed-in user (through "su")
from the serial console, which is root's.
"""
import time
from c3test import *


def _user(vm):
    return vm.out('session').strip().rsplit(' ', 1)[-1]


def _alarm(vm, args, user=None):
    """Run the alarm command as the signed-in user (or the one named): su has no -c, so become that user in
    the serial shell and leave again."""
    mark = vm.mark()
    vm.send('su %s\r' % (user or _user(vm)))
    vm.expect(r'[#$] ', 10, mark=mark, what="the shell of that user")
    try:
        return vm.sh('alarm %s' % args, ok=True)[1]
    finally:
        mark = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 10, mark=mark, what="root's shell again")

def _row(vm, key, user=None):
    """The line of that key in the alarm list, or ''"""
    for line in _alarm(vm, '', user).split('\n'):
        if line.split()[:1] == [key]:
            return line
    return ''


def _start(vm):
    vm.need_hooks()
    if _user(vm) == 'root':
        raise Skip('needs a desktop session of an ordinary user')
    vm.out('notify clear')


def _ring(vm, key, title, snooze=0, user=None):
    _alarm(vm, 'alert 2 %d %s %s' % (snooze, key, title))
    vm.wait_text(title, timeout=10)


def test_stop_button_ends_the_alarm(vm):
    _start(vm)
    _ring(vm, 'a-stop', 'ring-stop', snooze=10)
    check_in('ringing', _row(vm, 'a-stop'), "state while it rings")
    check(vm.has_text('Snooze 10m'), "no button with the minutes")
    vm.click_text('Stop')
    wait_for(lambda: not vm.has_text('ring-stop'), 5, what="the card to close")
    wait_for(lambda: not _row(vm, 'a-stop'), 5, what="the alarm to be removed")


def test_snooze_button_rings_again(vm):
    _start(vm)
    _ring(vm, 'a-snooze', 'ring-snooze', snooze=1)
    vm.click_text('Snooze 1m')
    wait_for(lambda: not vm.has_text('ring-snooze'), 5, what="the card to close")
    wait_for(lambda: 'snoozed' in _row(vm, 'a-snooze'), 5, what="the state snoozed")
    vm.wait_text('ring-snooze', timeout=80)
    check(not vm.has_text('Snooze 0m') and 'ringing' in _row(vm, 'a-snooze'), "not ringing again")
    vm.click_text('Stop')
    wait_for(lambda: not _row(vm, 'a-snooze'), 5, what="the alarm to be removed")


test_snooze_button_rings_again.timeout = 150        # it waits out a snooze of one minute


def test_click_on_the_card_stops_it(vm):
    _start(vm)
    _ring(vm, 'a-body', 'ring-body')
    check(not vm.has_text('Snooze 0m'), "a Snooze button without a snooze time")
    vm.click_text('ring-body')
    wait_for(lambda: not _row(vm, 'a-body'), 5, what="the alarm to be removed")
    check(not vm.has_text('ring-body'), "the card is still there")


def test_sign_out_and_in(vm):
    _start(vm)
    user = _user(vm)
    _ring(vm, 'a-leave', 'ring-leave')
    vm.out('session logout')
    wait_for(lambda: _user(vm) != user, 30, what="the sign-out")
    # signed out: root's alarms are the armed ones again, as after boot
    vm.out('alarm alert 2 0 a-root ring-root')
    wait_for(lambda: 'ringing' in vm.out('alarm'), 10, what="root's alarm to ring while nobody is signed in")
    vm.out('alarm cancel a-root')
    check_in('ringing', _row(vm, 'a-leave', user), "the user's alarm is still stored as ringing")
    vm.out('session login %s -n' % user)
    wait_for(lambda: 'Missed' in vm.out('notify list') and 'ring-leave' in vm.out('notify list'), 15,
             what="the alarm nobody answered to be reported as missed")
    check(not _row(vm, 'a-leave', user), "the missed one-time alarm is still listed")


def _as_user(vm, command):
    """Run a command as the signed-in user and return its output."""
    mark = vm.mark()
    vm.send('su %s\r' % _user(vm))
    vm.expect(r'[#$] ', 10, mark=mark, what="the shell of that user")
    try:
        return vm.sh(command)[1]
    finally:
        mark = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 10, mark=mark, what="root's shell again")


def test_an_alarm_of_an_app_without_the_permission_shows_nothing(vm):
    """The kernel posts alarms, so it has to apply the app's notification permission itself (docs/system/alarms.md,
    "Permission"). The entry still fires: a one-time one is gone afterwards."""
    _start(vm)
    user = _user(vm)
    vm.out('sandbox install sandboxdemo nags Nags')
    try:
        vm.out('sandbox deny nags notifications %s' % user)
        check_in('set', _as_user(vm, 'nags alarm 2 nag-denied'), "a denied app may still set an alarm")
        wait_for(lambda: 'nag-denied' not in _as_user(vm, 'nags alarms'), 20, what="the entry to fire and go")
        time.sleep(1)
        check(not vm.has_text('nag-denied'), "a denied app's alarm was shown")
        check('nag-denied' not in vm.out('notify list'), "a denied app's alarm is in the history")

        vm.out('sandbox allow nags notifications %s' % user)
        check_in('set', _as_user(vm, 'nags alarm 2 nag-allowed'), "setting it")
        vm.wait_text('nag-allowed', timeout=15)
        check_in('nag-allowed', vm.out('notify list'), "history")
    finally:
        vm.out('sandbox forget nags')


def test_an_app_with_a_window_is_asked_when_it_sets_an_alarm(vm):
    _start(vm)
    vm.out('sandbox install sandboxdemo asks Asks')
    try:
        _as_user(vm, 'asks alarm-ask 30 asked-later &')
        vm.wait_window('Sandbox Demo', timeout=10)
        vm.click_text('Allow', timeout=10)
        wait_for(lambda: 'asked-later' in _as_user(vm, 'asks alarms'), 10, what="the alarm to be set")
        vm.wait_text('asked-later', timeout=45)
    finally:
        vm.out('sandbox forget asks')


test_an_app_with_a_window_is_asked_when_it_sets_an_alarm.timeout = 120
