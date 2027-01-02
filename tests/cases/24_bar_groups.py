"""The dock with several windows of one app (docs/ui/dock.md): one cell per app, two short lines, and a list of its
windows. The files are opened from a shell, which needs no Files window."""
import re
import time
from c3test import *

CELL, ROW = 40, 22                            # cell of the dock, row height of its list
PINK = (0xC9, 0x8F, 0xB0)                     # UI_DS_PINK (sdk/include/uitheme.h)


def _cells(vm):
    """[(x of the cell, window count, window id)] of the dock."""
    out = vm.out('wininfo')
    return [(int(x) - CELL // 2, int(n), int(i))
            for i, x, n in re.findall(r'^chip id=(-?\d+) at=(\d+),\d+ windows=(\d+)', out, re.M)]


def _top(vm):
    """The top of the cells: the box without its border."""
    return int(re.search(r'^dock x=\d+ y=(\d+)', vm.out('wininfo'), re.M).group(1)) + 1


def _group(vm):
    """The one cell with more than one window."""
    cells = [c for c in _cells(vm) if c[1] > 1]
    check_eq(len(cells), 1, "cells with several windows")
    return cells[0]


def _popup(vm):
    return vm.wininfo()[1]['popup']


def _click_cell(vm, x):
    vm.click(x + CELL // 2, _top(vm) + CELL // 2)


def _list_top(vm, rows):
    """The top of the list, which stands on the dock: borders 1, padding 4, the rows."""
    return _top(vm) - 1 - (rows * ROW + 10) + 1


def _row(vm, x, i, rows=3):
    """A point on row i of the list above the cell at x."""
    return x + 100, _list_top(vm, rows) + 5 + ROW * i + ROW // 2


def _titles(vm, x, rows):
    """The titles listed, top to bottom."""
    top = _list_top(vm, rows)
    found = [t for t in vm.texts() if t.x == x + 25 and top < t.y < top + 5 + ROW * rows]    # 1, 8, mark, 6, title
    return [t.s for t in sorted(found, key=lambda t: t.y)]


def _focused(vm):
    return next((w.title for w in vm.windows() if w.focus), None)


def _mark_pixels(vm, x):
    """Which columns of the cell's bottom line have the accent: a set of x offsets."""
    y = _top(vm) + CELL - 1
    img = vm.screendump()
    return {dx for dx in range(CELL) if img.px(x + dx, y) != img.px(x, y)}


def _open_three(vm):
    vm.out('mkdir -p /root/bar && echo a > /root/bar/a.txt && echo b > /root/bar/b.txt && echo c > /root/bar/c.txt')
    for name in ('a', 'b', 'c'):
        vm.launch('editor /root/bar/%s.txt' % name, '%s.txt' % name)


def test_one_cell_and_its_marks(vm):
    vm.out('echo a > /root/one.txt')
    w = vm.launch('editor /root/one.txt', 'one.txt')
    cells = [c for c in _cells(vm) if c[2] == w.id]
    check_eq([c[1] for c in cells], [1], "windows of the cell")
    x = cells[0][0]
    vm.move(400, 400)
    check_eq(_mark_pixels(vm, x), set(range(14, 26)), "one window: a 12 px line")
    vm.close_window(w)
    wait_for(lambda: vm.windows() == [], 6, what="the window to close")
    _open_three(vm)
    x, count, _ = _group(vm)
    check_eq(count, 3, "windows of the cell")
    vm.move(400, 400)
    check_eq(_mark_pixels(vm, x), set(range(11, 18)) | set(range(22, 29)), "several windows: two 7 px lines")


def test_the_list_opens_and_closes(vm):
    x = _group(vm)[0]
    _click_cell(vm, x)
    check_eq(_popup(vm), POPUP_WINDOW_LIST, "popup after a click on the cell")
    vm.move(400, 400)
    wait_for(lambda: vm.screendump().px(x + 1, _top(vm) + 1) == PINK, 3, what="the cell of the open list in the accent")
    check_eq(_titles(vm, x, 3), ['a.txt', 'b.txt', 'c.txt'], "titles, as the windows were opened")
    _click_cell(vm, x)
    check_eq(_popup(vm), POPUP_NONE, "a second click closes it")
    _click_cell(vm, x)
    vm.key('esc')
    check_eq(_popup(vm), POPUP_NONE, "Esc closes it")
    _click_cell(vm, x)
    vm.click(700, 500)
    check_eq(_popup(vm), POPUP_NONE, "a click outside closes it")


def test_choosing_a_row_raises_and_restores(vm):
    x = _group(vm)[0]
    _click_cell(vm, x)
    vm.click(*_row(vm, x, 0))
    check_eq((_popup(vm), _focused(vm)), (POPUP_NONE, 'a.txt'), "the chosen window")
    vm.click(*vm.window('a.txt').minimize)
    wait_for(lambda: vm.window('a.txt').minimized, 3, what="a.txt to be minimized")
    _click_cell(vm, x)
    check_eq(_titles(vm, x, 3), ['a.txt', 'b.txt', 'c.txt'], "a minimized window stays listed, in its place")
    vm.click(*_row(vm, x, 0))
    wait_for(lambda: not vm.window('a.txt').minimized and vm.window('a.txt').focus, 3, what="a.txt restored")


def test_keys(vm):
    x = _group(vm)[0]
    check_eq(_focused(vm), 'a.txt', "the active window")
    _click_cell(vm, x)
    vm.move(700, 500)
    vm.key('down')                              # from the active row
    vm.key('down')
    vm.key('ret')
    check_eq((_popup(vm), _focused(vm)), (POPUP_NONE, 'c.txt'), "two rows down")
    _click_cell(vm, x)
    vm.move(700, 500)
    vm.key('up')
    vm.key('ret')
    check_eq(_focused(vm), 'b.txt', "one row up")


def test_screenshots(vm):
    """Not a check of pixels: the pictures for the owner, dark and light."""
    x = _group(vm)[0]
    vm.click(*vm.window('b.txt').minimize)
    wait_for(lambda: vm.window('b.txt').minimized, 3, what="b.txt to be minimized")
    for name, dark in (('dark', 1), ('light', 0)):
        vm.out('settings set ui.dark %d' % dark)
        time.sleep(1.0)
        vm.move(700, 500)
        vm.screendump('bar-windows-closed-%s' % name)
        _click_cell(vm, x)
        vm.move(*_row(vm, x, 1))              # the minimized window's row, to show a chosen row
        time.sleep(0.5)
        vm.screendump('bar-windows-menu-%s' % name)
        vm.key('esc')


def test_down_to_one_window(vm):
    for name in ('c', 'b'):
        _click_cell(vm, _group(vm)[0])
        vm.click(*_row(vm, _group(vm)[0], 'abc'.index(name), 'abc'.index(name) + 1))
        w = vm.window('%s.txt' % name)
        vm.close_window(w)
        wait_for(lambda: vm.window('%s.txt' % name) is None, 6, what="%s.txt to close" % name)
    a = vm.window('a.txt')
    x = [c[0] for c in _cells(vm) if c[2] == a.id][0]
    vm.move(700, 500)
    check_eq(_mark_pixels(vm, x), set(range(14, 26)), "one window again: one line")
    _click_cell(vm, x)
    check_eq(_popup(vm), POPUP_NONE, "with one window a click works as before")
    wait_for(lambda: vm.window('a.txt').minimized, 3, what="the click to minimize the active window")


def test_the_lock_screen_closes_the_list(vm):
    """Last: the screen stays locked (the account of the tests has no password to unlock with)."""
    vm.launch('editor /root/bar/c.txt', 'c.txt')      # a second window again
    x = _group(vm)[0]
    _click_cell(vm, x)
    vm.out('session lock')
    wait_for(lambda: _popup(vm) == POPUP_NONE, 4, what="the list to close with the screen locked")
