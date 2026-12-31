"""Partial redraw: an app redraws only what changed, and nothing old may stay on the screen.

The other GUI tests have every frame drawn in full while they read text (setting ui.full_redraw), which would
hide a mistake here. So these tests act with the setting off, take a picture, then have the whole window drawn
again and compare: what was on the screen must already have been what a full redraw shows.
"""
import time
from c3test import *


def _partial(vm):
    vm.out('settings set ui.full_redraw 0')
    vm._full_redraw = False                 # the next look for text turns it on again
    time.sleep(0.6)


def _region(win):
    return win.x, win.y, win.w, win.h + win.top


def _picture(vm, win):
    vm.move(798, 598)                       # no pointer and no hover effect in the window
    time.sleep(1.0)
    x, y, w, h = _region(win)
    return vm.screendump().crop_bytes(x, y, w, h)


def _differing(a, b, width):
    """Bounding box of the pixels that differ between two crops of the same size, or None."""
    points = [(i // 3 % width, i // 3 // width) for i in range(0, len(a), 3) if a[i:i + 3] != b[i:i + 3]]
    if not points:
        return None
    xs, ys = [p[0] for p in points], [p[1] for p in points]
    return min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1


def _check_nothing_stale(vm, win, what):
    shown = _picture(vm, win)
    vm.out('settings set ui.full_redraw 1')
    vm._full_redraw = True
    full = _picture(vm, win)
    _partial(vm)
    box = _differing(shown, full, min(win.w, vm.screen[0] - win.x))      # crop_bytes clips at the screen
    # a text caret may have blinked between the two pictures: a thin upright bar
    check(box is None or (box[2] <= 3 and box[3] <= 24),
          "after %s the window differs from a full redraw in the area x=%d y=%d w=%d h=%d" % ((what,) + (box or (0, 0, 0, 0))))


def _text_centers(vm, win, *labels):
    return [vm.wait_text(label, win).center for label in labels]


def test_after_clicks_that_change_a_number(vm):
    vm.need_hooks()
    w = vm.launch('counter', 'Counter')
    plus, = _text_centers(vm, w, '+')
    _partial(vm)
    before = _picture(vm, w)
    for _ in range(11):                                  # through two digits
        vm.click(*plus)
    check(_picture(vm, w) != before, "the clicks changed nothing on screen")
    _check_nothing_stale(vm, w, "eleven clicks on +")
    vm.close_window(w)


def test_after_typing_and_replacing_a_selection(vm):
    w = vm.launch('editor', 'Editor')
    _partial(vm)
    vm.type('a long first line that will be replaced')
    vm.key('ret')
    vm.type('and a second one')
    _check_nothing_stale(vm, w, "typing two lines")
    vm.key('ctrl', 'a')
    _check_nothing_stale(vm, w, "selecting everything")
    vm.type('short')
    _check_nothing_stale(vm, w, "replacing the selection with a shorter text")
    vm.sh('kill %d' % w.pid, ok=True)
    vm.wait_no_window(pid=w.pid)


def test_after_changing_pages(vm):
    w = vm.launch('prefs', 'System Settings')
    # (not About: its uptime changes every second)
    wait_for(lambda: vm.find_text('Appearance', w), 20, what="the sidebar of System Settings")
    name = 'Users' if vm.find_text('Search settings', w) else 'Users & Groups'       # restyled or not
    users, look = _text_centers(vm, w, name, 'Appearance')
    _partial(vm)
    for name, at in (('Users', users), ('Appearance', look), ('Users', users)):
        vm.click(*at)
        _check_nothing_stale(vm, w, "opening the %s page" % name)
    vm.close_window(w)


def test_after_moving_one_window_over_another(vm):
    a = vm.launch('counter', 'Counter')
    b = vm.launch('hellogui', 'Hello')
    _partial(vm)
    b = vm.window('Hello')
    gx, gy = b.grip
    vm.drag(gx, gy, gx + 90, gy + 60)
    b = vm.window('Hello')
    _check_nothing_stale(vm, b, "dragging a window")
    vm.close_window(b)
    a = vm.window('Counter')
    _check_nothing_stale(vm, a, "closing the window that covered this one")
    vm.close_window(a)
