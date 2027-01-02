"""Notifications: the toast, the history panel behind the bell, mute, Do Not Disturb and the rate limit.

Status: run and passing on a tree with the NOTIF-1 fix (a toast keeps its own content). They are posted with the `notify`
command under made-up app names (`notify as <app> ...`), so that each test has its own rate limit.
"""
import time
from c3test import *


def _post(vm, app, title, body='', want='sent'):
    st, out = vm.sh('notify as %s %s %s' % (app, title, body))
    check_in('notify: %s' % want, out, "posting %r as %s" % (title, app))


def _shown(vm, text):
    return vm.find_text(text) is not None


def _bell(vm):
    vm.click(*vm.wininfo()[1]['bell'])


def test_toast_appears_and_goes_away(vm):
    vm.need_hooks()
    _post(vm, 'alpha', 'toast-title', 'toast-body')
    vm.wait_text('toast-title', timeout=3)
    check(_shown(vm, 'toast-body'), "the toast has no body")
    wait_for(lambda: not _shown(vm, 'toast-title'), 7, what="the toast to go away (4 s)")


def test_click_dismisses_the_toast(vm):
    vm.need_hooks()
    _post(vm, 'beta', 'click-me')
    t = vm.wait_text('click-me', timeout=3)
    vm.click(*t.center)
    wait_for(lambda: not _shown(vm, 'click-me'), 2, what="the toast to be dismissed by a click")


def test_bell_opens_the_history_newest_first(vm):
    vm.need_hooks()
    vm.out('notify clear')
    _post(vm, 'gamma', 'older-one')
    _post(vm, 'gamma', 'newer-one')
    _bell(vm)
    vm.wait_text('Notifications')
    old, new = vm.wait_text('older-one'), vm.wait_text('newer-one')
    check(new.y < old.y, "the newer notification is not above the older one")
    _bell(vm)
    wait_for(lambda: not _shown(vm, 'Notifications'), 3, what="the panel to close")


def test_clear_all_empties_the_history(vm):
    vm.need_hooks()
    _post(vm, 'delta', 'to-be-cleared')
    _bell(vm)
    vm.click_text('Clear all')
    vm.wait_text('No notifications')
    check_eq(vm.out('notify list'), '', "history after Clear all")
    _bell(vm)


def test_rate_limit_per_app(vm):
    """Three in five seconds per app; another app is not held back by it."""
    vm.out('notify clear')
    for i in range(3):
        _post(vm, 'noisy', 'n%d' % i)
    _post(vm, 'noisy', 'n3', want='rate limited')
    _post(vm, 'quiet', 'still-fine')


def test_muted_app_is_refused_and_unmuted_again(vm):
    vm.out('notify mute muffled')
    _post(vm, 'muffled', 'unheard', want='muted')
    check('unheard' not in vm.out('notify list'), "a muted app's notification is in the history")
    vm.out('notify unmute muffled')
    _post(vm, 'muffled', 'heard-again')


def test_do_not_disturb_keeps_history_without_a_toast(vm):
    vm.need_hooks()
    time.sleep(4.5)                                              # no toast of an earlier test left on screen
    vm.out('settings set notify.dnd 1')
    _post(vm, 'epsilon', 'silent-one')
    time.sleep(1)
    check(not _shown(vm, 'silent-one'), "a toast was shown with Do Not Disturb on")
    check_in('silent-one', vm.out('notify list'), "history with Do Not Disturb on")
    vm.out('settings set notify.dnd 0')


def test_do_not_disturb_also_covers_a_toast_already_on_screen(vm):
    vm.need_hooks()
    _post(vm, 'eta', 'shown-before')
    vm.wait_text('shown-before', timeout=3)
    vm.out('settings set notify.dnd 1')
    _post(vm, 'eta', 'arrives-in-silence')
    time.sleep(0.7)
    shown, kept = _shown(vm, 'arrives-in-silence'), _shown(vm, 'shown-before')
    vm.out('settings set notify.dnd 0')
    check(not shown, "the toast that was still on screen shows the new notification although Do Not Disturb is on")
    check(kept, "the toast that was already on screen did not keep its own text")
    check_in('arrives-in-silence', vm.out('notify list'), "history of what arrived under Do Not Disturb")
    wait_for(lambda: not _shown(vm, 'shown-before'), 7, what="the old toast to end after its 4 s")


def test_long_text_is_cut_not_broken(vm):
    """Titles are cut at 47 bytes and bodies at 95. One at a time: a built-in command takes 160 bytes of
    arguments in all."""
    vm.out('notify clear')
    _post(vm, 'zeta', 'T' * 80)
    line = vm.out('notify list').strip()
    check_in('T' * 47, line, "title")
    check('T' * 48 not in line, "the title was not cut: %r" % line)
    vm.out('notify clear')
    _post(vm, 'theta', 't', 'B' * 120)
    line = vm.out('notify list').strip()
    check_in('B' * 95, line, "body")
    check('B' * 96 not in line, "the body was not cut: %r" % line)


def _history(vm, title):
    """Open the panel and click the row with that title."""
    _bell(vm)
    vm.click_text(title)


def _panel_open(vm):
    return _shown(vm, 'Notifications')


def _fresh_history(vm):
    """No window, an empty history and a closed panel, whatever an earlier test left behind."""
    vm.need_hooks()
    if _panel_open(vm):
        _bell(vm)
    vm.close_all_windows()
    vm.out('notify clear')


def test_a_history_row_opens_the_sending_app(vm):
    """The reported case: the toast is gone, the row in the history is all that is left."""
    _fresh_history(vm)
    _post(vm, 'taskmgr', 'open-from-history')
    wait_for(lambda: not _shown(vm, 'open-from-history'), 7, what="the toast to go away")
    _history(vm, 'open-from-history')
    vm.wait_window('Task Manager')
    wait_for(lambda: not _panel_open(vm), 3, what="the panel to close")
    vm.close_all_windows()


def test_a_history_row_without_an_app_does_nothing(vm):
    """"reboot" is a shell command, not a program of the system image: a row must never run it. An installed app
    with the id of a system program ("taskmgr") must not open that program either."""
    _fresh_history(vm)
    _post(vm, 'reboot', 'no-program')
    _post(vm, 'app:taskmgr', 'not-the-system-one')
    wait_for(lambda: not _shown(vm, 'not-the-system-one'), 7, what="the toast to go away")
    mark = vm.mark()
    _history(vm, 'no-program')
    time.sleep(1)
    check(_panel_open(vm), "a row with nothing to open closed the panel")
    vm.click_text('not-the-system-one')
    time.sleep(2)
    check(vm.window('Task Manager') is None, "an installed app opened the system program of its name")
    check_in('alive', vm.out('echo alive'), "the system still answers")
    check('Booting' not in vm.since(mark), "a command ran")
    if _panel_open(vm):
        _bell(vm)


def test_a_history_row_never_answers_a_live_entry(vm):
    _fresh_history(vm)
    out = vm.out('notifytest post -s -a -app taskmgr -b Stop still-ringing')
    nid = out.split('id=')[1].split()[0]
    try:
        vm.wait_text('still-ringing', timeout=3)
        mark = vm.mark()
        _bell(vm)
        vm.wait_text('Notifications')
        # On a narrow screen the card stands over the left part of the panel: click the row to the right of it.
        clear = vm.wait_text('Clear all')
        row = min((t for t in vm.texts() if t.s == 'still-ringing'), key=lambda t: -t.x)
        vm.click(clear.x, row.center[1])
        vm.wait_window('Task Manager')
        time.sleep(0.5)
        check('[notifytest]' not in vm.since(mark), "a row ran on_action: %r" % vm.since(mark))
        check(_shown(vm, 'still-ringing'), "the card is gone")
    finally:
        check_in('closed=1', vm.out('notifytest close %s' % nid), "the entry is still live")
        vm.close_all_windows()


def test_a_running_installed_app_is_brought_forward_not_started_again(vm):
    """The card of an installed app and its row in the history both lead to the one instance (docs/apps/apps.md,
    "One instance"). The app is the notification demo installed under another id."""
    _fresh_history(vm)
    vm.out('sandbox install notifydemo pinger Pinger')

    def instances():
        return [pid for pid, name in vm.tasks().items() if name == 'pinger']

    def one_instance(what):
        time.sleep(2)                                           # long enough for a second copy to appear
        check_eq(len(instances()), 1, "processes of the app after %s" % what)
        check_eq(len([w for w in vm.windows() if w.title == 'Notify demo']), 1, "windows after %s" % what)

    try:
        _post(vm, 'app:pinger', 'row-when-closed')
        _bell(vm)
        vm.click_text('row-when-closed')                        # not running: the row starts it
        vm.wait_window('Notify demo')
        one_instance("a row with the app closed")
        _post(vm, 'app:pinger', 'row-when-open')
        wait_for(lambda: not _shown(vm, 'row-when-open'), 7, what="the toast to go away")
        _bell(vm)
        vm.click_text('row-when-open')
        one_instance("a row with the app open")
        out = vm.out('notifytest post -s -a -p -app pinger -o again card-when-open')
        nid = out.split('id=')[1].split()[0]
        vm.click(*vm.wait_text('card-when-open', timeout=3).center)
        one_instance("a click on a card with arguments")
        vm.out('notifytest close %s' % nid)
    finally:
        vm.close_all_windows()
        vm.out('sandbox forget pinger')
