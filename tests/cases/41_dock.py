"""The top bar's menus and the dock (docs/graphics/gui.md, "The top bar"; docs/ui/dock.md)."""
import re
from c3test import *

POPUP_DOCK_MENU = 8


def _dock(vm):
    """(box as x, y, w, h; shown) and {app: (center, windows)}."""
    out = vm.out('wininfo')
    d = re.search(r'^dock x=(\d+) y=(\d+) w=(\d+) h=(\d+) shown=(\d)', out, re.M)
    cells = {a: ((int(x), int(y)), int(n))
             for x, y, n, a in re.findall(r'^chip id=-?\d+ at=(\d+),(\d+) windows=(\d+) app=(\S+)', out, re.M)}
    return tuple(int(v) for v in d.groups()[:4]), d.group(5) == '1', cells


def _menus(vm):
    return re.findall(r'^menu at=\d+,\d+ title=(.+)$', vm.out('wininfo'), re.M)


def _popup(vm):
    return vm.wininfo()[1]['popup']


def test_the_bar_shows_the_menus_of_the_active_window(vm):
    vm.need_hooks()
    d = vm.launch('desktop', 'Desktop')             # the shell's test session has none of its own
    wait_for(lambda: _menus(vm) == ['File', 'View'], 5, what="the desktop's menus with nothing open")
    w = vm.launch('counter', 'Counter')
    check_eq(_menus(vm), ['File', 'Window', 'Help'], "menus of an app that declares none")
    vm.key('f10')
    check_eq(_popup(vm), POPUP_WINDOW_MENU, "F10 opens the first menu")
    vm.key('right')
    vm.wait_text('Minimise')
    vm.key('esc')
    check_eq(_popup(vm), POPUP_NONE, "Esc closes it")
    vm.key('f10')
    vm.click_text('Close window')
    vm.wait_no_window(pid=w.pid)
    vm.sh('kill %d' % d.pid)


def test_the_dock_starts_keeps_and_lists(vm):
    (_, y, _, h), shown, cells = _dock(vm)
    check(shown, "the dock is not on the screen")
    check_eq(y + h, vm.screen[1], "the dock touches the bottom edge")
    check_eq(list(cells)[:4], ['explorer', 'terminal', 'prefs', 'taskmgr'], "the kept apps")
    w = vm.launch('counter', 'Counter')
    cells = _dock(vm)[2]
    check_eq(cells['counter'][1], 1, "windows of an open app")
    vm.click(*cells['counter'][0], button='right')
    check_eq(_popup(vm), POPUP_DOCK_MENU, "a right click opens the app's menu")
    vm.click_text('Keep in dock')
    wait_for(lambda: 'counter' in vm.out('settings get dock.apps'), 3, what="the app to be kept")
    vm.click(*_dock(vm)[2]['counter'][0], button='right')
    vm.click_text('Quit')
    vm.wait_no_window(pid=w.pid)
    check_eq(_dock(vm)[2]['counter'][1], 0, "a kept app stays without a window")
    vm.click(*_dock(vm)[2]['counter'][0])
    w = vm.wait_window('Counter')
    vm.close_window(w)
    vm.click(*_dock(vm)[2]['counter'][0], button='right')
    vm.click_text('Remove from dock')
    wait_for(lambda: 'counter' not in _dock(vm)[2], 3, what="the app to leave the dock")


def test_a_dragged_app_moves(vm):
    cells = _dock(vm)[2]
    vm.drag(*cells['explorer'][0], *cells['prefs'][0])
    wait_for(lambda: list(_dock(vm)[2])[0] == 'terminal', 3, what="Files to move along the dock")
    vm.out('settings set dock.apps explorer,terminal,prefs,taskmgr')


def test_hiding_and_the_room_it_takes(vm):
    w = vm.launch('editor /root/dock.txt', 'dock.txt')
    bar, (sw, sh) = vm.wininfo()[1]['bar'], vm.screen
    vm.click(*w.maximize)
    wait_for(lambda: not _dock(vm)[1], 3, what="the dock to hide for a maximised window")
    m = vm.window('dock.txt')
    check_eq((m.y + m.top + m.h), sh, "a maximised window reaches the bottom")
    vm.move(sw // 2, sh - 1)
    wait_for(lambda: _dock(vm)[1], 3, what="the dock to come back at the edge")
    vm.screendump('dock-revealed')
    vm.move(sw // 2, sh // 2)
    wait_for(lambda: not _dock(vm)[1], 3, what="the dock to go again")
    vm.out('settings set dock.hide 0')
    wait_for(lambda: _dock(vm)[1], 3, what="a dock that never hides")
    m = vm.window('dock.txt')
    check_eq((m.y + m.top + m.h), _dock(vm)[0][1], "a maximised window ends at the dock")
    for name, edge in (('left', 0), ('right', 2)):
        vm.out('settings set dock.edge %d' % edge)
        wait_for(lambda: _dock(vm)[0][0] == (0 if edge == 0 else sw - 41), 3, what="the dock on the %s" % name)
        vm.screendump('dock-%s' % name)
    vm.out('settings set dock.edge 1 && settings set dock.hide 1 && settings set ui.dark 1')
    vm.screendump('dock-dark')
    vm.out('settings set ui.dark 0')
    vm.close_window(vm.window('dock.txt'))


def test_the_trash_opens(vm):
    (x, y, w, h), _, _ = _dock(vm)
    vm.click(x + w - 25, y + h // 2)
    w = vm.wait_window('Files')
    vm.wait_text('Empty Trash', w)
    vm.close_window(w)
