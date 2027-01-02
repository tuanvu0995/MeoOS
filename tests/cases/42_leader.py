"""The Leader key (docs/ui/text-input.md, "Global shortcuts"): the tap, the window shortcuts, the drags, its work
inside an app, and Alt as the Leader key."""
import time
from c3test import *

LEADER = 'meta_l'


def _key_state(vm, key, down):
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': key}}}])
    time.sleep(.06)


def _held_drag(vm, x0, y0, x1, y1, button='left'):
    _key_state(vm, LEADER, True)
    vm.move(x0, y0)
    vm.button(True, button)
    for i in range(1, 7):
        vm.move(x0 + (x1 - x0) * i // 6, y0 + (y1 - y0) * i // 6)
    vm.button(False, button)
    _key_state(vm, LEADER, False)
    time.sleep(.5)


def _popup(vm):
    return vm.wininfo()[1]['popup']


def test_leader_tap_opens_and_closes_the_start_menu(vm):
    vm.key(LEADER)
    wait_for(lambda: _popup(vm) == POPUP_START, 5, what="the start menu")
    vm.key(LEADER)
    wait_for(lambda: _popup(vm) == POPUP_NONE, 5, what="the start menu to close")
    vm.key(LEADER, 'x')                             # another key in between: no tap
    time.sleep(.3)
    check_eq(_popup(vm), POPUP_NONE, "popup after Leader with a key")


def test_leader_window_shortcuts(vm):
    vm.key(LEADER, 'ret')
    w = vm.wait_window('Terminal')
    time.sleep(1)
    screen_w = vm.screen[0]
    start = (w.x, w.y, w.w, w.h)
    vm.key(LEADER, 'ctrl', 'left')
    wait_for(lambda: vm.window(pid=w.pid).x == 0 and vm.window(pid=w.pid).w == screen_w // 2, 5, what="the left half")
    vm.key(LEADER, 'ctrl', 'up')
    wait_for(lambda: vm.window(pid=w.pid).w == screen_w, 5, what="the whole width")
    vm.key(LEADER, 'ctrl', 'down')
    wait_for(lambda: (lambda n: (n.x, n.y, n.w, n.h) == start)(vm.window(pid=w.pid)), 5, what="the old place")
    n = vm.window(pid=w.pid)
    cx, cy = n.x + n.w // 2, n.y + n.top + n.h // 2
    _held_drag(vm, cx, cy, cx + 40, cy + 30)
    m = vm.window(pid=w.pid)
    check_eq((m.x, m.y), (n.x + 40, n.y + 30), "place after a Leader drag")
    cx, cy = m.x + m.w * 3 // 4, m.y + m.top + m.h * 3 // 4
    _held_drag(vm, cx, cy, cx - 40, cy - 30, button='right')
    r = vm.window(pid=w.pid)
    check(r.w < m.w and r.h < m.h and (r.x, r.y) == (m.x, m.y), "a Leader right drag resizes: %r" % r)
    vm.key(LEADER, 'shift', 'd')
    wait_for(lambda: vm.window(pid=w.pid).minimized, 5, what="the desktop shown")
    vm.key(LEADER, '2')                             # the second cell of the bar: Terminal
    wait_for(lambda: not vm.window(pid=w.pid).minimized, 5, what="Terminal back")
    vm.key(LEADER, 'w')
    vm.wait_no_window('Terminal')


def test_leader_in_an_app(vm):
    w = vm.launch('editor /root/leader.txt', 'leader.txt')
    time.sleep(1)
    vm.type('ab')
    vm.key(LEADER, 'a')
    vm.key(LEADER, 'c')
    vm.key('right')
    vm.key(LEADER, 'v')
    vm.key(LEADER, 's')
    wait_for(lambda: vm.out('cat /root/leader.txt').strip() == 'abab', 6, what="copy, paste and save with Leader")
    vm.key(LEADER, 'm')
    wait_for(lambda: vm.window(pid=w.pid).minimized, 5, what="the window minimised")
    vm.click(*dict((c[0], c[1]) for c in vm.wininfo()[1]['chips'])[w.id])
    wait_for(lambda: not vm.window(pid=w.pid).minimized, 5, what="the window back")
    vm.key('f10')                                   # the File menu: its shortcuts are written with the paw
    time.sleep(.6)
    vm.screendump('menu-paw')
    vm.key('esc')
    vm.key(LEADER, 'q')
    wait_for(lambda: vm.window(pid=w.pid) is None, 6, what="the app to quit")


def test_leader_n_opens_a_new_window(vm):
    vm.key(LEADER, 'ret')
    w = vm.wait_window('Terminal')
    time.sleep(1)
    vm.key(LEADER, 'n')
    wait_for(lambda: len([x for x in vm.windows() if x.title == w.title]) == 2, 6, what="a second Terminal")
    vm.key(LEADER, 'q')
    vm.wait_no_window('Terminal')


def test_leader_leaves_ctrl_c_to_the_terminal(vm):
    vm.key(LEADER, 'ret')
    w = vm.wait_window('Terminal')
    time.sleep(2)
    vm.type('sleep 60\n')
    time.sleep(1)
    vm.key('ctrl', 'c')
    time.sleep(.5)
    vm.type('echo ok > /tmp/interrupted\n')
    wait_for(lambda: vm.sh('cat /tmp/interrupted')[0] == 0, 8, what="the shell after Ctrl+C")
    vm.key(LEADER, 'q')
    vm.wait_no_window('Terminal')


def test_leader_on_alt(vm):
    vm.out('settings set keyboard.leader_alt 1')
    time.sleep(1)
    try:
        vm.key('alt', 'ret')
        w = vm.wait_window('Terminal')
        vm.key('alt', 'w')
        vm.wait_no_window('Terminal')
    finally:
        vm.out('settings set keyboard.leader_alt 0')
    time.sleep(1)


def test_leader_settings_page(vm):
    w = vm.launch('prefs keyboard', 'System Settings')
    check(vm.wait_text('Leader key', w), "the row")
    vm.click_text('Alt', w)
    wait_for(lambda: vm.out('settings get keyboard.leader_alt').strip().endswith('1'), 5, what="the choice saved")
    vm.click_text('Cmd / Win', w)
    wait_for(lambda: vm.out('settings get keyboard.leader_alt').strip().endswith('0'), 5, what="the default again")
    vm.screendump('keyboard-page')
    vm.click_text('Shortcuts', w)
    vm.click_text('Windows', w)
    check(vm.wait_text('+Shift+D', w), "the table of shortcuts")
    vm.close_window(w)
