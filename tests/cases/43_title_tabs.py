"""Tabs in the title bar (docs/graphics/gui.md), with the sample program tabsdemo, which says in its window what the widget
reported. In the image only when built with UI_GALLERY=1."""
import re
import time

from c3test.vm import Skip, TestFailure, check, check_eq, wait_for

STRIP_X = 64        # where the app's strip begins
TAB = 160           # a tab of full width, the line after it included
MIDDLE = 13         # the row in the middle of the bar
EV_KEY, EV_CLOSE = 2, 7     # WIN_EV_* of sdk/include/win.h


def _open(vm, cmd):
    try:
        w = vm.launch(cmd, None)
    except TestFailure:
        raise Skip('tabsdemo is in the image only when built with UI_GALLERY=1')
    check(vm.wait_text('ready', w), "tabsdemo drew nothing")
    return w


def _tab(w, i):
    """The middle of the i-th tab, while all have the full width."""
    return (w.x + STRIP_X + 1 + i * TAB + 60, w.y + MIDDLE)


def _close_of(w, i):
    return (w.x + STRIP_X + 1 + i * TAB + TAB - 1 - 4 - 8, w.y + MIDDLE)


def _says(vm, w, what):
    check(vm.wait_text(what, w, exact=False), "the app was not told %r" % what)


def test_title_tabs_select_move_close_new(vm):
    """A click selects, a drag moves a tab and not the window, the close button and "+" work."""
    w = _open(vm, 'tabsdemo')
    check_eq(w.top, 0, "rows of the system above the app's pixels")
    check_eq(w.h, 260 + 26, "the client area includes the bar")
    vm.click(*_tab(w, 1))
    _says(vm, w, 'Select(1) active=1 tabs=3')
    # past the middle of the third tab: the moved one goes after it
    vm.drag(*_tab(w, 1), _tab(w, 2)[0] + 60, w.y + MIDDLE)
    _says(vm, w, 'Move { from: 1, to: 2 } active=2')
    now = vm.window(pid=w.pid)
    check_eq((now.x, now.y), (w.x, w.y), "a drag on a tab moved the window")
    vm.click(*_close_of(w, 0))
    _says(vm, w, 'Close(0) active=1 tabs=2')
    vm.click(w.x + STRIP_X + 1 + 2 * TAB + 12, w.y + MIDDLE)
    _says(vm, w, 'New active=2 tabs=3')
    vm.close_window(w)


def test_title_tabs_free_part_is_the_systems(vm):
    """Beside the tabs the bar moves the window and a double click maximizes it; the app hears nothing."""
    w = _open(vm, 'tabsdemo')
    free = (w.x + w.w - 30, w.y + MIDDLE)
    vm.drag(free[0], free[1], free[0] + 40, free[1] + 40)
    moved = wait_for(lambda: (lambda n: n if (n.x, n.y) == (w.x + 40, w.y + 40) else None)(vm.window(pid=w.pid)),
                     5, what="the window to move")
    free = (moved.x + moved.w - 30, moved.y + MIDDLE)
    vm.click(*free, double=True)
    big = wait_for(lambda: (lambda n: n if n.maximized else None)(vm.window(pid=w.pid)), 5, what="maximize")
    check_eq(big.top, 0, "rows of the system above the app's pixels, maximized")
    vm.click(big.x + big.w - 30, big.y + MIDDLE, double=True)
    wait_for(lambda: not vm.window(pid=w.pid).maximized, 5, what="restore")
    check(vm.wait_text('ready', vm.window(pid=w.pid)), "the app was sent input from the system's part of the bar")
    vm.close_window(vm.window(pid=w.pid))


def test_title_tabs_arrow_lists_all(vm):
    """With too many tabs an arrow lists all of them; Esc closes the list and a choice from it selects the tab."""
    w = _open(vm, 'tabsdemo 20')
    # the arrow stands before "+", which ends 48 columns before the window's right edge
    arrow = (w.x + w.w - 48 - 24 - 13, w.y + MIDDLE)
    vm.click(*arrow)
    check(vm.wait_text('News today', w), "the list did not open")
    vm.key('esc')
    wait_for(lambda: not [t for t in vm.texts() if t.pid == w.pid and t.s == 'News today'], 5, what="Esc to close the list")
    vm.click(*arrow)
    vm.click_text('Docs', w, nth=1)      # the first is the tab, the second the row of the list
    _says(vm, w, 'Select(2) active=2 tabs=20')
    vm.close_window(w)


def test_title_tabs_top_edge_resizes(vm):
    """The grab area of the top edge wins over a tab."""
    w = _open(vm, 'tabsdemo')
    x = _tab(w, 1)[0]
    vm.drag(x, w.y + 1, x, w.y - 29)
    wait_for(lambda: vm.window(pid=w.pid).h == w.h + 30, 5, what="the window to grow")
    check(vm.wait_text('ready', vm.window(pid=w.pid)), "the press on the edge reached the tab")
    vm.close_window(vm.window(pid=w.pid))


def test_title_tabs_full_screen_has_no_bar(vm):
    """In full screen the surface is the screen and no strip is drawn; leaving it brings the tabs back."""
    w = _open(vm, 'tabsdemo')
    vm.click_text('Full screen', w)
    full = wait_for(lambda: (lambda n: n if n.w == vm.screen[0] else None)(vm.window(pid=w.pid)), 5,
                    what="full screen")
    check_eq(full.h, vm.screen[1], "the client area is the screen")
    wait_for(lambda: not [t for t in vm.texts() if t.pid == w.pid and t.s == 'Docs'], 5, what="the tabs to go")
    vm.key('esc')
    wait_for(lambda: vm.window(pid=w.pid).w == w.w, 5, what="the window to come back")
    vm.click(*_tab(vm.window(pid=w.pid), 2))
    _says(vm, w, 'Select(2) active=2 tabs=3')
    vm.close_window(vm.window(pid=w.pid))


def test_title_tabs_speaker_mutes(vm):
    """A click on a tab's speaker is told to the app and does not select the tab."""
    w = _open(vm, 'tabsdemo 4')
    # four tabs share the room, 144 pixels each; the speaker is left of the close button
    speaker = (w.x + STRIP_X + 1 + 3 * 145 + 144 - 4 - 16 - 8, w.y + MIDDLE)
    vm.click(*speaker)
    _says(vm, w, 'Mute(3) active=0 tabs=4')
    vm.click(*speaker)
    _says(vm, w, 'Mute(3) active=0 tabs=4')
    vm.close_window(w)


def test_title_tabs_own_shape(vm):
    """An app's own drawing takes the place of the tab's; a click on its rectangle still selects."""
    w = _open(vm, 'tabsdemo own')
    check(vm.wait_text('* Weather', w), "the app's function did not draw the tab")
    vm.click(*_tab(w, 1))
    _says(vm, w, 'Select(1) active=1 tabs=3')
    vm.close_window(w)


def test_title_tabs_leader_w_closes_a_tab(vm):
    """Beside a "Close tab" item on Leader+W the key is the app's and Leader+Shift+W closes the window; without
    the item Leader+W closes the window as everywhere."""
    vm.need_hooks()
    mark = vm.mark()
    vm.sh('gtest inj win tabbed 203040 tabs &')
    w = vm.wait_window('tabbed')
    time.sleep(0.5)

    def asked():
        return re.findall(r'ev tabbed t=%d ' % EV_CLOSE, vm.since(mark))

    vm.key('meta_l', 'w')
    time.sleep(0.5)
    check(re.search(r'ev tabbed t=%d .* k=77 ' % EV_KEY, vm.since(mark)), "Leader+W did not reach the app")
    check(not asked(), "Leader+W asked the window to close")
    vm.key('meta_l', 'shift', 'w')
    time.sleep(0.5)
    check_eq(len(asked()), 1, "close requests after Leader+Shift+W")
    vm.sh('gtest inj close %d' % w.id)

    mark = vm.mark()
    vm.sh('gtest inj win tabbed 203040 tabsplain &')
    w = vm.wait_window('tabbed')
    time.sleep(0.5)
    vm.key('meta_l', 'w')
    time.sleep(0.5)
    check_eq(len(asked()), 1, "close requests after Leader+W without the item")
    vm.sh('gtest inj close %d' % w.id)
