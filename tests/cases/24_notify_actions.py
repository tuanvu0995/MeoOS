"""Notifications with actions (notify_post_ex): the buttons, the click on the body, the stack and its queue,
Do Not Disturb, mute, the lock screen and the ordinary toast next to them.

Only kernel code can post these, so the tests use the `notifytest` hook (gui/test_hooks.c), which logs every
answer as "[notifytest] id=<id> action=<n>" on the console. The presses are real pointer input.
"""
import re
import time
from c3test import *

STICKY = '-s -a'
live = []                                   # ids posted by the running test


def _post(vm, title, opts=STICKY, body='', want=0):
    out = vm.out('notifytest post %s %s %s' % (opts, title, body))
    m = re.search(r'notifytest: res=(-?\d+) id=(\d+)', out)
    check(m, "no result from notifytest: %r" % out)
    check_eq(int(m.group(1)), want, "result of posting %r (%s)" % (title, opts))
    nid = int(m.group(2))
    if nid:
        live.append(nid)
    return nid


def _close_all(vm):
    while live:
        vm.out('notifytest close %d' % live.pop())
    vm.out('notify clear')
    wait_for(lambda: not vm.has_text('Stop'), 6, what="the cards to go away")


def _start(vm):
    vm.need_hooks()
    _close_all(vm)


def _shown(vm, text):
    return vm.find_text(text) is not None


def _answer(vm, mark, nid, action):
    vm.expect(r'\[notifytest\] id=%d action=%d' % (nid, action), 5, mark=mark, what="the answer %d" % action)


def _no_answer(vm, mark):
    time.sleep(0.5)
    check('[notifytest]' not in vm.since(mark), "on_action ran: %r" % vm.since(mark))


def test_buttons_answer_and_close(vm):
    _start(vm)
    for label, action in (('Stop', 1), ('Snooze', 0)):
        nid = _post(vm, 'wake-%d' % action, STICKY + ' -b Snooze -b Stop', 'seven')
        vm.wait_text('wake-%d' % action, timeout=3)
        m = vm.mark()
        vm.click_text(label)
        _answer(vm, m, nid, action)
        wait_for(lambda: not _shown(vm, 'wake-%d' % action), 3, what="the card to close")
        check_in('closed=0', vm.out('notifytest close %d' % nid), "close after the answer")


def test_a_lone_button_is_action_0(vm):
    _start(vm)
    nid = _post(vm, 'lone', STICKY + ' -b Stop')
    vm.wait_text('lone', timeout=3)
    m = vm.mark()
    vm.click_text('Stop')
    _answer(vm, m, nid, 0)


def test_a_press_beside_the_buttons_is_no_answer(vm):
    _start(vm)
    _post(vm, 'near-miss', STICKY + ' -b Stop')
    title, stop = vm.wait_text('near-miss', timeout=3), vm.wait_text('Stop')
    m = vm.mark()
    vm.click(title.x + 4, stop.center[1])                       # the button row, left of the button
    vm.click(*title.center, button='right')                     # not the main button
    _no_answer(vm, m)
    check(_shown(vm, 'near-miss'), "the card is gone")


def test_click_on_the_body_opens_the_app(vm):
    _start(vm)
    # the "app" is the test hook itself: its arguments make it print a line
    nid = _post(vm, 'open-me', STICKY + ' -app notifytest -o "close 0" -b Stop')
    t = vm.wait_text('open-me', timeout=3)
    m = vm.mark()
    vm.click(*t.center)
    _answer(vm, m, nid, 2)
    vm.expect(r'notifytest: closed=0', 5, mark=m, what="the output of the started program")


def test_an_installed_app_never_starts_a_command(vm):
    """An installed app is started by the path of its program: with no such program nothing runs, even though
    its id is the name of a command."""
    _start(vm)
    nid = _post(vm, 'from-package', STICKY + ' -p -app notifytest -o "close 0"')
    t = vm.wait_text('from-package', timeout=3)
    check(_shown(vm, 'app:notifytest'), "no sender line for an installed app")
    m = vm.mark()
    vm.click(*t.center)
    _answer(vm, m, nid, 2)
    time.sleep(1)
    check('closed=' not in vm.since(m), "the command ran: %r" % vm.since(m))


def test_three_stacked_five_waiting(vm):
    _start(vm)
    ids = [_post(vm, 'card-%d' % i, STICKY + ' -b Stop') for i in range(8)]
    _post(vm, 'card-8', STICKY, want=-5)                        # NOTIFY_FULL
    vm.wait_text('card-2', timeout=3)
    y = [vm.wait_text('card-%d' % i).y for i in range(3)]
    check(y[0] < y[1] < y[2], "the oldest is not on top: %r" % y)
    check(not _shown(vm, 'card-3'), "a fourth card is on screen")
    m = vm.mark()
    vm.click_text('Stop', nth=1)
    _answer(vm, m, ids[1], 0)
    vm.wait_text('card-3', timeout=3)
    check(not _shown(vm, 'card-1'), "the answered card is still there")
    check_in('closed=1', vm.out('notifytest close %d' % ids[6]), "closing a waiting entry")
    check_in('closed=1', vm.out('notifytest close %d' % ids[0]), "closing a visible entry")
    vm.wait_text('card-4', timeout=3)
    _no_answer(vm, vm.mark())


def test_the_ordinary_toast_keeps_working_and_its_own_text(vm):
    _start(vm)
    _post(vm, 'stays', STICKY + ' -b Stop', 'card-body')
    _post(vm, 'second-card', STICKY)
    vm.wait_text('second-card', timeout=3)
    m = vm.mark()
    vm.out('notify as plain plain-toast plain-body')            # it lives 4 s: everything below is quick
    t = vm.wait_text('plain-toast', timeout=3)
    texts = {x.s: x for x in vm.texts(200)}
    check('plain-body' in texts and 'card-body' in texts, "not all texts on screen: %r" % sorted(texts))
    check(t.y > texts['second-card'].y > texts['stays'].y, "the toast is not below the cards")
    vm.click(*t.center)
    wait_for(lambda: not _shown(vm, 'plain-toast'), 3, what="the toast to be dismissed")
    _no_answer(vm, m)
    check(_shown(vm, 'stays'), "the card went with the toast")


def test_do_not_disturb_shows_only_alarms(vm):
    _start(vm)
    vm.out('settings set notify.dnd 1')
    try:
        _post(vm, 'quiet-one', '-s')
        _post(vm, 'alarm-one', STICKY)
        check_eq(_post(vm, 'history-only', ''), 0, "id of an entry without flags under Do Not Disturb")
        vm.wait_text('alarm-one', timeout=3)
        check(not _shown(vm, 'quiet-one') and not _shown(vm, 'history-only'), "shown under Do Not Disturb")
        check_in('history-only', vm.out('notify list'), "history")
    finally:
        vm.out('settings set notify.dnd 0')
    vm.wait_text('quiet-one', timeout=3)
    check(not _shown(vm, 'history-only'), "an entry without flags came back")


def test_muted_and_invalid_requests_are_refused(vm):
    _start(vm)
    vm.out('notify mute muffled')
    _post(vm, 'unheard', STICKY + ' -app muffled', want=-3)
    vm.out('notify unmute muffled')
    _post(vm, 'bad-args', STICKY + ' -o "a;reboot"', want=-6)
    _post(vm, 'bad-label', STICKY + ' -b 1234567890123456', want=-6)
    check('unheard' not in vm.out('notify list'), "a muted app's entry is in the history")


def test_without_sticky_it_ends_by_itself_and_is_rate_limited(vm):
    _start(vm)
    m = vm.mark()
    for i in range(3):
        _post(vm, 'short-%d' % i, '-app brief -b Stop')
    _post(vm, 'short-3', '-app brief', want=-5)
    _post(vm, 'sticky-anyway', STICKY + ' -app brief')          # not rate limited
    vm.wait_text('short-0', timeout=3)
    wait_for(lambda: not _shown(vm, 'short-0'), 9, what="the card without STICKY to end")
    vm.wait_text('sticky-anyway', timeout=3)
    _no_answer(vm, m)


def test_clear_all_and_the_panel_leave_live_entries(vm):
    _start(vm)
    nid = _post(vm, 'survivor', STICKY + ' -b Stop')
    vm.wait_text('survivor', timeout=3)
    vm.click(*vm.wininfo()[1]['bell'])
    vm.wait_text('Notifications')
    vm.click_text('Clear all')
    vm.wait_text('No notifications')
    check(_shown(vm, 'survivor'), "Clear all took the card away")
    m = vm.mark()
    vm.click_text('Stop')                                       # beside the open panel
    _answer(vm, m, nid, 0)
    check(_shown(vm, 'Notifications'), "answering a card closed the panel")
    vm.click(*vm.wininfo()[1]['bell'])


def test_the_default_button_lights_up_under_the_pointer(vm):
    _start(vm)
    _post(vm, 'hover-me', STICKY + ' -b Snooze -b Stop')
    vm.wait_text('hover-me', timeout=3)
    stop = vm.wait_text('Stop')
    x, y = stop.x - 4, stop.center[1]                           # inside the button, beside its label
    vm.move(10, 500)
    time.sleep(0.3)
    before = vm.screendump().px(x, y)
    vm.move(x, y - 6)
    time.sleep(0.3)
    after = vm.screendump().px(x, y)
    check(before != after, "no hover colour: %r" % (before,))
    vm.move(10, 500)
    time.sleep(0.3)
    check_eq(vm.screendump().px(x, y), before, "the colour after the pointer left")


def test_locked_screen_keeps_them_queued(vm):
    _start(vm)
    # a password, so that the lock screen can be passed: the console's root may set it without the old one
    user = vm.out('session').strip().rsplit(' ', 1)[-1]
    password = 'unlock-me-1'
    m = vm.mark()
    vm.send('passwd %s\r' % user)
    for prompt in ('New password: ', 'Retype new password: '):
        vm.expect(prompt, 20, mark=m)
        time.sleep(0.2)
        vm.send(password + '\r')
    vm.expect(r'updated successfully.*?[#$] ', 40, mark=m, what="the password to be set")
    vm.out('session lock')
    try:
        _post(vm, 'while-locked', STICKY + ' -b Stop')
        _post(vm, 'plain-while-locked', '-app locked')
        time.sleep(5)                                           # longer than a card without STICKY lives
    finally:
        vm.type(password)
        vm.key('ret')
    wait_for(lambda: vm.out('session').startswith('active'), 40, what="the screen to be unlocked")
    vm.wait_text('while-locked', timeout=4)
    vm.wait_text('plain-while-locked', timeout=3)               # its time starts now
    _close_all(vm)
