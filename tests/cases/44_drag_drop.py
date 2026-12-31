"""Dragging files in Files: onto folders, between windows, to the Trash and to the pinned folders of the sidebar."""
import time
from c3test import *

ROOT = '/root/drag'


def _fresh(vm, *names):
    """A folder of its own for one test: names ending in '/' are folders, the others small files."""
    vm.sh('rm -rf %s /root/.appdata/files; mkdir -p %s' % (ROOT, ROOT), ok=True)
    for name in names:
        if name.endswith('/'):
            vm.sh('mkdir -p %s/%s' % (ROOT, name), ok=True)
        else:
            vm.sh('printf %s > %s/%s' % (name.split('/')[-1], ROOT, name), ok=True)


def _files(vm, path=ROOT):
    w = vm.launch('explorer %s' % path, 'Files')
    vm.wait_text('Places', w, timeout=20)
    return w


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what="the window's task to end")


def _there(vm, path, what):
    wait_for(lambda: vm.sh('test -e %s && echo yes || echo no' % path)[1].strip().endswith('yes'), 8, what=what)


def _gone(vm, path, what):
    wait_for(lambda: vm.sh('test -e %s && echo yes || echo no' % path)[1].strip().endswith('no'), 8, what=what)


def _row(vm, w, label):
    """The middle of a name in the list or the sidebar of window `w`."""
    return vm.wait_text(label, w, timeout=10).center


def _drag(vm, w, source, x, y, holding=()):
    """Drag the row `source` to (x, y), with keys held from before the drop."""
    sx, sy = _row(vm, w, source)
    for k in holding:
        vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': k}}}])
    time.sleep(.2)
    vm.drag(sx, sy, x, y, steps=12)
    for k in holding:
        vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': False, 'key': {'type': 'qcode', 'data': k}}}])
    time.sleep(.5)


def test_drag_a_file_onto_a_folder_moves_it_and_with_ctrl_copies(vm):
    _fresh(vm, 'target/', 'one.txt', 'two.txt')
    w = _files(vm)
    _drag(vm, w, 'one.txt', *_row(vm, w, 'target'))
    _there(vm, ROOT + '/target/one.txt', "the file to be in the folder")
    _gone(vm, ROOT + '/one.txt', "the moved file to leave")
    check(vm.find_text('one.txt', w) is None, "the list still shows the moved file")
    _drag(vm, w, 'two.txt', *_row(vm, w, 'target'), holding=('ctrl',))
    _there(vm, ROOT + '/target/two.txt', "the copy to be in the folder")
    _there(vm, ROOT + '/two.txt', "the copied file to stay")
    _close(vm, w)


def test_drag_several_selected_files(vm):
    _fresh(vm, 'target/', 'a.txt', 'b.txt', 'c.txt')
    w = _files(vm)
    vm.click(*_row(vm, w, 'a.txt'))
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': 'shift'}}}])
    vm.click(*_row(vm, w, 'c.txt'))
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': False, 'key': {'type': 'qcode', 'data': 'shift'}}}])
    _drag(vm, w, 'b.txt', *_row(vm, w, 'target'))
    for name in ('a.txt', 'b.txt', 'c.txt'):
        _there(vm, '%s/target/%s' % (ROOT, name), "%s to be moved with the others" % name)
    _close(vm, w)


def test_drag_a_folder_onto_itself_or_its_own_folder_does_nothing(vm):
    _fresh(vm, 'outer/', 'keep.txt')
    w = _files(vm)
    x, y = _row(vm, w, 'outer')
    _drag(vm, w, 'outer', x + 40, y)
    _drag(vm, w, 'keep.txt', w.x + w.w - 60, w.y + w.top + w.h - 60)
    _there(vm, ROOT + '/outer', "the folder to stay")
    _there(vm, ROOT + '/keep.txt', "the file to stay")
    _gone(vm, ROOT + '/outer/outer', "a folder inside itself")
    _close(vm, w)


def test_drag_between_two_windows(vm):
    _fresh(vm, 'from/', 'to/', 'from/letter.txt')
    a = _files(vm, ROOT + '/from')
    b = _files(vm, ROOT + '/to')
    a = vm.window(pid=a.pid)
    # the second window covers most of the first: move it aside by its title bar
    vm.drag(b.x + b.w // 2, b.y + 10, b.x + b.w // 2 + 130, b.y + 210, steps=8)
    b = vm.window(pid=b.pid)
    vm.click(a.x + a.w // 2, a.y + 10)
    _drag(vm, a, 'letter.txt', b.x + b.w - 120, b.y + b.h - 60)
    _there(vm, ROOT + '/to/letter.txt', "the file to arrive in the other window")
    vm.wait_text('letter.txt', b, timeout=8)
    wait_for(lambda: vm.find_text('letter.txt', a) is None, 8, what="the first window to show that the file left")
    _close(vm, a)
    _close(vm, b)


def test_drag_to_the_trash_of_the_sidebar(vm):
    _fresh(vm, 'old.txt')
    w = _files(vm)
    _drag(vm, w, 'old.txt', *_row(vm, w, 'Trash'))
    _gone(vm, ROOT + '/old.txt', "the file to be moved to the Trash")
    _close(vm, w)


def test_drag_over_a_folder_opens_it(vm):
    _fresh(vm, 'deep/', 'deep/inside', 'file.txt')
    w = _files(vm)
    sx, sy = _row(vm, w, 'file.txt')
    tx, ty = _row(vm, w, 'deep')
    vm.move(sx, sy)
    vm.button(True)
    for i in range(1, 9):
        vm.move(sx + (tx - sx) * i // 8, sy + (ty - sy) * i // 8)
    time.sleep(1.2)
    vm.wait_text('inside', w, timeout=6)
    vm.move(w.x + w.w - 60, w.y + w.top + w.h - 60)
    vm.button(False)
    _there(vm, ROOT + '/deep/file.txt', "the file to be dropped in the opened folder")
    _close(vm, w)


def test_escape_cancels_a_drag(vm):
    _fresh(vm, 'target/', 'stay.txt')
    w = _files(vm)
    sx, sy = _row(vm, w, 'stay.txt')
    tx, ty = _row(vm, w, 'target')
    vm.move(sx, sy)
    vm.button(True)
    vm.move(sx, sy - 10)
    vm.move(tx, ty)
    time.sleep(.3)
    vm.key('esc')
    vm.button(False)
    time.sleep(1)
    _there(vm, ROOT + '/stay.txt', "the file to stay after Esc")
    _gone(vm, ROOT + '/target/stay.txt', "a cancelled drop")
    _close(vm, w)


def test_pin_a_folder_by_dragging_and_unpin_it_by_dragging_out(vm):
    _fresh(vm, 'projects/', 'note.txt')
    w = _files(vm)
    check(vm.find_text('Pinned', w) is None, "a heading with nothing pinned")
    trash = vm.wait_text('Trash', w)
    devices = vm.wait_text('Devices', w)
    _drag(vm, w, 'projects', trash.center[0], devices.y + 2)
    vm.wait_text('Pinned', w, timeout=8)
    _there(vm, ROOT + '/projects', "pinning to leave the folder where it is")
    wait_for(lambda: ROOT + '/projects' in vm.sh('cat /root/.appdata/files/pins')[1], 6, what="the pin to be saved")
    pin = [t for t in vm.texts() if t.pid == w.pid and t.s == 'projects']
    pin = min(pin, key=lambda t: t.x)
    vm.drag(pin.center[0], pin.center[1], w.x + w.w - 80, w.y + w.top + w.h - 60, steps=12)
    wait_for(lambda: vm.find_text('Pinned', w) is None, 8, what="the pinned row to leave")
    _there(vm, ROOT + '/projects', "unpinning to leave the folder where it is")
    _close(vm, w)


def test_pin_from_the_menu_follows_a_rename_and_shows_a_missing_folder(vm):
    _fresh(vm, 'work/')
    w = _files(vm)
    vm.click(*_row(vm, w, 'work'), button='right')
    vm.click_text('Pin to sidebar', w)
    vm.wait_text('Pinned', w)
    vm.click(*max((t for t in vm.texts() if t.pid == w.pid and t.s == 'work'), key=lambda t: t.x).center)
    vm.key('f2')
    vm.type('job\n')
    wait_for(lambda: ROOT + '/job' in vm.sh('cat /root/.appdata/files/pins')[1], 8, what="the pin to follow the rename")
    vm.sh('rmdir %s/job' % ROOT, ok=True)
    vm.key('ctrl', 'r')
    time.sleep(.5)
    vm.click(*min((t for t in vm.texts() if t.pid == w.pid and t.s == 'job'), key=lambda t: t.x).center)
    vm.wait_text('Folder not found', w)
    vm.click_text('Unpin', w)
    wait_for(lambda: vm.find_text('Pinned', w) is None, 8, what="the missing folder to be unpinned")
    _close(vm, w)


def test_files_menus(vm):
    _fresh(vm, 'x.txt')
    w = _files(vm)
    vm.click_text('Go')
    vm.click_text('Home')
    vm.wait_text('drag', w)
    vm.click_text('File')
    vm.click_text('New folder')
    vm.wait_text('Rename', w, timeout=8)       # the new folder waits for its name
    time.sleep(.6)
    vm.key('esc')
    wait_for(lambda: vm.find_text('Rename', w) is None, 8, what="the question to close")
    _there(vm, '"/root/New folder"', "the folder to be made")
    vm.sh('rmdir "/root/New folder"', ok=True)
    _close(vm, w)


def test_a_popup_menu_shows_shortcuts_with_the_paw(vm):
    """A folder's menu: its first group, shortcuts as the menu bar writes them, and Hidden files by its key."""
    _fresh(vm, 'work/', '.secret')
    w = _files(vm)
    vm.click(*_row(vm, w, 'work'), button='right')
    first = [vm.wait_text(label, w, timeout=8).y for label in ('Open', 'Pin to sidebar', 'Preview', 'Share...', '+C')]
    check_eq(first, sorted(first), "the order of the folder's menu")
    check(vm.find_text('Ctrl+C', w) is None, "a popup menu that writes Ctrl")
    vm.key('esc')
    wait_for(lambda: vm.find_text('Pin to sidebar', w) is None, 8, what="the menu to close")
    check(vm.find_text('.secret', w) is None, "a hidden file is listed")
    vm.key('ctrl', 'h')
    vm.wait_text('.secret', w, timeout=8)
    vm.key('ctrl', 'h')
    wait_for(lambda: vm.find_text('.secret', w) is None, 8, what="the hidden file to be left out again")
    _close(vm, w)


def test_pictures_of_a_drag_and_of_the_pins(vm):
    """For the design check, light: a drag over a folder, the line that pins, and a pinned folder that is gone."""
    vm.out('settings set ui.dark 0')
    _fresh(vm, 'Work/', 'Pictures/', 'notes.md')
    w = _files(vm)
    sx, sy = _row(vm, w, 'notes.md')
    tx, ty = _row(vm, w, 'Pictures')
    vm.move(sx, sy)
    vm.button(True)
    for i in range(1, 9):
        vm.move(sx + (tx - sx) * i // 8, sy + (ty - sy) * i // 8)
    time.sleep(.4)
    vm.screendump('drag-over-folder-light')
    vm.key('esc')
    vm.button(False)
    time.sleep(.6)
    devices = vm.wait_text('Devices', w)
    sx, sy = _row(vm, w, 'Work')
    vm.move(sx, sy)
    vm.button(True)
    vm.move(sx, sy - 8)
    vm.move(devices.center[0] + 10, devices.y + 2)
    time.sleep(.4)
    vm.screendump('drag-pin-line-light')
    vm.button(False)
    vm.wait_text('Pinned', w, timeout=8)
    vm.screendump('pinned-light')
    vm.sh('rmdir %s/Work' % ROOT, ok=True)
    vm.key('ctrl', 'r')
    time.sleep(.5)
    vm.click(*min((t for t in vm.texts() if t.pid == w.pid and t.s == 'Work'), key=lambda t: t.x).center)
    vm.wait_text('Folder not found', w)
    time.sleep(.5)
    vm.screendump('pin-missing-light')
    _close(vm, w)


def _key(vm, name, down):
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}}}])
    time.sleep(.2)


def _lift(vm, w, source, x, y):
    """Press on the row `source` and drag to (x, y), the button still held."""
    sx, sy = _row(vm, w, source)
    vm.move(sx, sy)
    vm.button(True)
    for i in range(1, 9):
        vm.move(sx + (x - sx) * i // 8, sy + (y - sy) * i // 8)
    time.sleep(.4)


def _icons(vm, w):
    vm.click_text('View')
    vm.click_text('Icons')
    vm.wait_text('Places', w)
    time.sleep(1)


def _pins(vm):
    return [l for l in vm.sh('cat /root/.appdata/files/pins')[1].split() if l.startswith('/')]


def _pinned_row(vm, w, name):
    """The row of a pinned folder: the leftmost text of that name."""
    wait_for(lambda: vm.find_text(name, w) is not None, 8, what="the row %r" % name)
    return min((t for t in vm.texts() if t.pid == w.pid and t.s == name), key=lambda t: t.x).center


def _pin_two(vm, w):
    for name in ('alpha', 'beta'):
        row = max((t for t in vm.texts() if t.pid == w.pid and t.s == name), key=lambda t: t.x)
        vm.click(*row.center, button='right')
        vm.click_text('Pin to sidebar', w)
        time.sleep(.8)
    wait_for(lambda: _pins(vm) == [ROOT + '/alpha', ROOT + '/beta'], 8, what="two pins")


def test_drag_in_the_icon_view_one_and_several(vm):
    _fresh(vm, 'target/', 'one.txt', 'two.txt', 'three.txt')
    w = _files(vm)
    _icons(vm, w)
    _drag(vm, w, 'one.txt', *_row(vm, w, 'target'))
    _there(vm, ROOT + '/target/one.txt', "one icon to be moved")
    vm.click(*_row(vm, w, 'three.txt'))
    _key(vm, 'ctrl', True)
    vm.click(*_row(vm, w, 'two.txt'))
    _key(vm, 'ctrl', False)
    _drag(vm, w, 'two.txt', *_row(vm, w, 'target'))
    _there(vm, ROOT + '/target/two.txt', "the first of two icons to be moved")
    _there(vm, ROOT + '/target/three.txt', "the second of two icons to be moved")
    vm.click_text('View')
    vm.click_text('List')
    _close(vm, w)


def test_reorder_two_pins_and_keep_them_over_esc(vm):
    _fresh(vm, 'alpha/', 'beta/')
    w = _files(vm)
    _pin_two(vm, w)
    ax, ay = _pinned_row(vm, w, 'alpha')
    bx, by = _pinned_row(vm, w, 'beta')
    vm.drag(bx, by, ax, ay - 9, steps=8)
    wait_for(lambda: _pins(vm) == [ROOT + '/beta', ROOT + '/alpha'], 8, what="the second pin to come first")
    bx, by = _pinned_row(vm, w, 'beta')
    vm.move(bx, by)
    vm.button(True)
    vm.move(bx + 300, by + 40)
    time.sleep(.4)
    vm.key('esc')
    vm.button(False)
    time.sleep(1)
    check_eq(_pins(vm), [ROOT + '/beta', ROOT + '/alpha'], "pins after Esc")
    _close(vm, w)


def test_unpin_by_right_click_and_by_dragging_over_another_window(vm):
    _fresh(vm, 'alpha/', 'beta/', 'other/')
    w = _files(vm)
    _pin_two(vm, w)
    vm.click(*_pinned_row(vm, w, 'alpha'), button='right')
    vm.click_text('Unpin', w)
    wait_for(lambda: _pins(vm) == [ROOT + '/beta'], 8, what="the row to be unpinned from its menu")
    b = _files(vm, ROOT + '/other')
    vm.drag(b.x + b.w // 2, b.y + 10, b.x + b.w // 2 + 130, b.y + 210, steps=8)
    b = vm.window(pid=b.pid)
    w = vm.window(pid=w.pid)
    vm.click(w.x + w.w // 2, w.y + 10)
    bx, by = _pinned_row(vm, w, 'beta')
    vm.drag(bx, by, b.x + b.w - 120, b.y + b.h - 60, steps=10)
    wait_for(lambda: _pins(vm) == [], 8, what="the row dragged onto another window to be unpinned")
    _there(vm, ROOT + '/beta', "the folder to stay where it is")
    _gone(vm, ROOT + '/other/beta', "a pinned row moving its folder")
    _close(vm, w)
    _close(vm, b)


def test_ctrl_and_shift_change_the_word_without_a_move_of_the_pointer(vm):
    _fresh(vm, 'target/', 'k.txt')
    w = _files(vm)
    _lift(vm, w, 'k.txt', *_row(vm, w, 'target'))
    _key(vm, 'ctrl', True)
    vm.screendump('drag-ctrl')
    vm.button(False)
    _key(vm, 'ctrl', False)
    _there(vm, ROOT + '/target/k.txt', "a copy with Ctrl pressed at rest")
    _there(vm, ROOT + '/k.txt', "the source of the copy")
    vm.key('backspace')                 # the folder under the resting pointer may have opened
    vm.wait_text('k.txt', w)
    vm.sh('rm %s/target/k.txt' % ROOT, ok=True)
    _lift(vm, w, 'k.txt', *_row(vm, w, 'target'))
    _key(vm, 'ctrl', True)
    _key(vm, 'ctrl', False)
    _key(vm, 'shift', True)
    vm.button(False)
    _key(vm, 'shift', False)
    _there(vm, ROOT + '/target/k.txt', "a move with Shift pressed at rest")
    _gone(vm, ROOT + '/k.txt', "the moved file")
    _close(vm, w)


def test_drag_a_thousand_files(vm):
    _fresh(vm, 'target/', 'many/')
    vm.sh('cd %s/many; i=0; while [ $i -lt 1000 ]; do : > f$i; i=$((i+1)); done; cd /' % ROOT, timeout=120, ok=True)
    w = _files(vm, ROOT)
    vm.sh('mv %s/target %s/many/0target' % (ROOT, ROOT), ok=True)
    _close(vm, w)
    w = _files(vm, ROOT + '/many')
    vm.wait_text('f0', w, timeout=20)
    vm.key('ctrl', 'a')
    time.sleep(1)
    _drag(vm, w, 'f0', *_row(vm, w, '0target'))
    # the folder is selected too and cannot go into itself: nothing moves
    _there(vm, ROOT + '/many/f0', "a drag with its own target among the items to be refused")
    vm.click(*_row(vm, w, 'f0'))
    vm.key('ctrl', 'a')
    _key(vm, 'ctrl', True)
    vm.click(*_row(vm, w, '0target'))
    _key(vm, 'ctrl', False)
    time.sleep(1)
    _drag(vm, w, 'f1', *_row(vm, w, '0target'))
    wait_for(lambda: vm.sh('ls %s/many/0target | wc -l' % ROOT)[1].split()[-1] == '1000', 90, step=2,
             what="a thousand files to be moved")
    _close(vm, w)


def test_the_target_window_goes_while_a_drag_is_over_it(vm):
    _fresh(vm, 'from/', 'to/', 'from/x.txt')
    a = _files(vm, ROOT + '/from')
    b = _files(vm, ROOT + '/to')
    vm.drag(b.x + b.w // 2, b.y + 10, b.x + b.w // 2 + 130, b.y + 210, steps=8)
    b = vm.window(pid=b.pid)
    a = vm.window(pid=a.pid)
    vm.click(a.x + a.w // 2, a.y + 10)
    _lift(vm, a, 'x.txt', b.x + b.w - 120, b.y + b.h - 60)
    vm.sh('kill %d' % b.pid, ok=True)
    time.sleep(1)
    vm.button(False)
    time.sleep(1)
    _there(vm, ROOT + '/from/x.txt', "the file to stay when the target has gone")
    _drag(vm, a, 'x.txt', a.x + a.w - 60, a.y + a.h - 40)
    _there(vm, ROOT + '/from/x.txt', "the source to work on")
    _close(vm, a)


def test_a_sandboxed_app_takes_dropped_files_and_reads_them_without_their_paths(vm):
    """The test program droptest, installed like any app, takes text files with `accept_files`."""
    vm.out('sandbox install droptest dropbox DropBox')
    _fresh(vm, 'a.txt', 'b.txt')
    mark = vm.mark()
    box = vm.launch('dropbox', 'Drop probe', timeout=30)
    w = _files(vm)
    vm.drag(w.x + w.w // 2, w.y + 10, w.x + w.w // 2 + 230, w.y + 200, steps=8)
    w = vm.window(pid=w.pid)
    box = vm.window(pid=box.pid)
    vm.click(*_row(vm, w, 'a.txt'))
    _key(vm, 'shift', True)
    vm.click(*_row(vm, w, 'b.txt'))
    _key(vm, 'shift', False)
    _drag(vm, w, 'a.txt', box.x + 30, box.y + box.top + 60)
    for name in ('a.txt', 'b.txt'):
        vm.expect(r'droptest: name=%s path=- data=\[%s\]' % (name.replace('.', r'\.'), name.replace('.', r'\.')), 10, mark=mark)
    _there(vm, ROOT + '/a.txt', "the dropped file to stay where it is")
    # the window that took the drop came to the front and covers Files: it closes first
    vm.close_window(box)
    _close(vm, w)
