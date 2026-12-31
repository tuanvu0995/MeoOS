"""Files: tabs in the title bar. Each keeps its folder, history, selection and search; files are dragged onto
them; the clipboard, undo and a copy under way are the window's."""
import time
from c3test import *

ROOT = '/root/tabs'
STRIP_X = 64        # where the strip begins
TAB = 160           # a tab of full width, the line after it included (up to three in this window)
MIDDLE = 13         # the row in the middle of the bar


def _fresh(vm, *paths):
    vm.sh('rm -rf %s /root/.appdata/files /root/.trash; mkdir -p %s' % (ROOT, ROOT), ok=True)
    for path in paths:
        folder = path if path.endswith('/') else path.rpartition('/')[0]
        if folder:
            vm.sh('mkdir -p %s/%s' % (ROOT, folder), ok=True)
        if not path.endswith('/'):
            vm.sh('printf %s > %s/%s' % (path.rpartition('/')[2], ROOT, path), ok=True)


def _files(vm):
    w = vm.launch('explorer %s' % ROOT, 'Files')
    vm.wait_text('Places', w, timeout=20)
    return w


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 8, what="the window's task to end")


def _is(vm, path, yes, what):
    want = 'yes' if yes else 'no'
    wait_for(lambda: vm.sh('test -e "%s" && echo yes || echo no' % path)[1].strip().endswith(want), 10, what=what)


def _bar(vm, w):
    """The titles in the title bar, from the left."""
    texts = [t for t in vm.texts() if t.pid == w.pid and t.y < w.y + 24 and t.y >= w.y]
    return [t.s for t in sorted(texts, key=lambda t: t.x) if t.x >= w.x + STRIP_X]


def _titles(vm, w, *want):
    wait_for(lambda: _bar(vm, w) == list(want), 8, what="the tabs %s" % (want,))


def _tab(w, i):
    return (w.x + STRIP_X + 1 + i * TAB + 60, w.y + MIDDLE)


def _close_of(w, i):
    return (w.x + STRIP_X + 1 + i * TAB + TAB - 1 - 4 - 8, w.y + MIDDLE)


def _menu_of(vm, w, name, choice):
    vm.click(*vm.wait_text(name, w, timeout=10).center, button='right')
    vm.click_text(choice)


def _gone(vm, w, label):
    wait_for(lambda: vm.find_text(label, w) is None, 8, what="'%s' to leave the list" % label)


def _hold(vm, w, name, x, y):
    """Pick the row up and keep it over (x, y), the button down."""
    sx, sy = vm.wait_text(name, w, timeout=10).center
    vm.move(sx, sy)
    vm.button(True)
    for i in range(1, 9):
        vm.move(sx + (x - sx) * i // 8, sy + (y - sy) * i // 8)


def test_new_and_close(vm):
    _fresh(vm, 'docs/', 'a.txt')
    w = _files(vm)
    check_eq(_bar(vm, w), [], "tabs with one tab")
    vm.key('ctrl', 't')
    _titles(vm, w, 'tabs', 'tabs')
    vm.click(w.x + STRIP_X + 1 + 2 * TAB + 12, w.y + MIDDLE)
    _titles(vm, w, 'tabs', 'tabs', 'tabs')
    vm.click(*_close_of(w, 2))
    _titles(vm, w, 'tabs', 'tabs')
    vm.click_text('File')
    vm.click_text('Close tab')
    wait_for(lambda: _bar(vm, w) == [], 8, what="the bar to go with the second tab")
    vm.click_text('File')
    check(vm.find_text('Close tab') is None, "Close tab with one tab")
    vm.key('esc')
    _close(vm, w)


def test_leader_w_closes_a_window_of_one_tab(vm):
    _fresh(vm, 'a.txt')
    w = _files(vm)
    vm.key('meta_l', 'w')
    wait_for(lambda: vm.ended(w.pid), 8, what="the window to close")


def test_leader_w_closes_a_tab_and_then_the_window(vm):
    _fresh(vm, 'a.txt')
    w = _files(vm)
    vm.key('ctrl', 't')
    _titles(vm, w, 'tabs', 'tabs')
    vm.key('meta_l', 'w')
    wait_for(lambda: _bar(vm, w) == [], 8, what="the tab to close")
    check(not vm.ended(w.pid), "the window closed with its tab")
    vm.key('meta_l', 'w')
    wait_for(lambda: vm.ended(w.pid), 8, what="the window to close")


def test_leader_shift_w_closes_a_window_with_tabs(vm):
    _fresh(vm, 'a.txt')
    w = _files(vm)
    vm.key('ctrl', 't')
    _titles(vm, w, 'tabs', 'tabs')
    vm.key('meta_l', 'shift', 'w')
    wait_for(lambda: vm.ended(w.pid), 8, what="the window to close")


def test_a_folder_opens_behind_and_each_tab_keeps_its_own(vm):
    _fresh(vm, 'docs/inner/', 'docs/letter.txt', 'a.txt', 'b.txt')
    w = _files(vm)
    vm.click(*vm.wait_text('b.txt', w).center)
    _menu_of(vm, w, 'docs', 'Open in new tab')
    _titles(vm, w, 'tabs', 'docs')
    vm.wait_text('a.txt', w, timeout=8)             # still the first tab
    vm.click(*vm.wait_text('b.txt', w).center)
    vm.click(*_tab(w, 1))
    vm.wait_text('letter.txt', w, timeout=8)
    _gone(vm, w, 'a.txt')
    vm.click(*vm.wait_text('inner', w).center, double=True)
    _titles(vm, w, 'tabs', 'inner')
    vm.click(*_tab(w, 0))
    vm.wait_text('a.txt', w, timeout=8)
    vm.wait_text('1 selected', w, exact=False, timeout=8)
    vm.click(*_tab(w, 1))
    vm.wait_text('This folder is empty', w, timeout=8)
    vm.key('backspace')                             # its own history and the way up
    vm.wait_text('letter.txt', w, timeout=8)
    _close(vm, w)


def test_a_middle_click_opens_a_folder_behind(vm):
    _fresh(vm, 'docs/letter.txt', 'a.txt')
    w = _files(vm)
    vm.click(*vm.wait_text('a.txt', w).center, button='middle')     # a file: nothing
    time.sleep(.5)
    check_eq(_bar(vm, w), [], "tabs after a middle click on a file")
    vm.click(*vm.wait_text('docs', w).center, button='middle')      # a row of the list
    _titles(vm, w, 'tabs', 'docs')
    vm.wait_text('a.txt', w, timeout=8)                             # still the first tab
    vm.click(*vm.wait_text('System', w).center, button='middle')    # a row of the sidebar
    _titles(vm, w, 'tabs', 'System', 'docs')                        # right of the tab shown
    vm.wait_text('a.txt', w, timeout=8)
    vm.click_text('View')
    vm.click_text('Icons')
    time.sleep(.5)
    texts = [t for t in vm.texts() if t.pid == w.pid and t.s == 'docs' and t.y > w.y + 60]
    vm.click(*max(texts, key=lambda t: t.x).center, button='middle')  # the item, right of the sidebar
    _titles(vm, w, 'tabs', 'docs', 'System', 'docs')
    vm.click_text('View')
    vm.click_text('List')
    _close(vm, w)


def test_each_tab_keeps_its_search(vm):
    _fresh(vm, 'docs/deep/note.txt', 'other/', 'a.txt')
    w = _files(vm)
    _menu_of(vm, w, 'other', 'Open in new tab')
    vm.click_text('Search', w)
    time.sleep(.3)
    vm.type('note')
    vm.wait_text('1 found', w, exact=False, timeout=15)
    vm.click(*_tab(w, 1))
    vm.wait_text('This folder is empty', w, timeout=8)
    vm.click(*_tab(w, 0))
    vm.wait_text('1 found', w, exact=False, timeout=15)
    vm.wait_text('docs/deep', w, timeout=8)
    _close(vm, w)


def test_a_drag_onto_a_tab_moves_into_its_folder(vm):
    _fresh(vm, 'docs/', 'move.txt')
    w = _files(vm)
    _menu_of(vm, w, 'docs', 'Open in new tab')
    _titles(vm, w, 'tabs', 'docs')
    _hold(vm, w, 'move.txt', *_tab(w, 1))
    vm.button(False)
    _is(vm, ROOT + '/docs/move.txt', True, "moved into the tab's folder")
    _is(vm, ROOT + '/move.txt', False, "gone from here")
    _gone(vm, w, 'move.txt')
    _close(vm, w)


def test_a_drag_held_over_a_tab_opens_it(vm):
    _fresh(vm, 'docs/inside.txt', 'carry.txt')
    w = _files(vm)
    _menu_of(vm, w, 'docs', 'Open in new tab')
    _titles(vm, w, 'tabs', 'docs')
    _hold(vm, w, 'carry.txt', *_tab(w, 1))
    time.sleep(1.3)
    vm.wait_text('inside.txt', w, timeout=6)
    vm.move(w.x + w.w - 60, w.y + w.h - 60)
    vm.button(False)
    _is(vm, ROOT + '/docs/carry.txt', True, "dropped in the opened tab")
    _close(vm, w)


def test_undo_from_another_tab_changes_the_files(vm):
    _fresh(vm, 'docs/kept.txt', 'gone.txt')
    w = _files(vm)
    _menu_of(vm, w, 'docs', 'Open in new tab')
    vm.click(*vm.wait_text('gone.txt', w).center)
    vm.key('delete')
    _is(vm, ROOT + '/gone.txt', False, "in the Trash")
    vm.click(*_tab(w, 1))
    vm.wait_text('kept.txt', w, timeout=8)
    vm.key('ctrl', 'z')
    _is(vm, ROOT + '/gone.txt', True, "back where it was")
    vm.wait_text('kept.txt', w, timeout=8)          # the tab shown still shows its own folder
    check(vm.find_text('gone.txt', w) is None, "another folder's item is listed")
    vm.click(*_tab(w, 0))
    vm.wait_text('gone.txt', w, timeout=8)
    _close(vm, w)


def test_a_copy_goes_on_when_its_tab_closes(vm):
    _fresh(vm, 'to/')
    vm.sh('cd %s; printf 0123456789abcdef > big; for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; '
          'do cat big big > big2; mv big2 big; done' % ROOT, timeout=60, ok=True)
    w = _files(vm)
    vm.click(*vm.wait_text('big', w).center)
    vm.key('ctrl', 'c')
    _menu_of(vm, w, 'to', 'Open in new tab')
    vm.click(*_tab(w, 1))
    vm.wait_text('This folder is empty', w, timeout=8)
    vm.key('ctrl', 'v')
    vm.click(*_close_of(w, 1))
    wait_for(lambda: vm.sh('cmp %s/big %s/to/big && echo same || echo not' % (ROOT, ROOT))[1].strip().endswith('same'), 60,
             what="the copy to be whole")
    _close(vm, w)


def test_a_tab_whose_folder_is_gone_shows_the_one_above(vm):
    _fresh(vm, 'gone/', 'a.txt')
    w = _files(vm)
    _menu_of(vm, w, 'gone', 'Open in new tab')
    _titles(vm, w, 'tabs', 'gone')
    vm.sh('rmdir %s/gone' % ROOT, ok=True)
    vm.click(*_tab(w, 1))
    vm.wait_text('a.txt', w, timeout=8)
    _titles(vm, w, 'tabs', 'tabs')
    _close(vm, w)
