"""Dragging on the desktop: its icons onto folders, Trash and empty places, and files between it and Files."""
import time

from c3test import *

# the test image signs an ordinary account in: the desktop does not run as root
HOME = '/home/tester'
OUT = HOME + '/dragfrom'


def _desktop(vm):
    return vm.window(title='Desktop')


def _own(vm):
    """What the console made as root is the desktop user's."""
    vm.sh('chown -R tester %s' % HOME, ok=True)


def _setup(vm, *names):
    """A desktop with these entries (names ending in '/' are folders), and nothing else."""
    time.sleep(3)
    vm.sign_in()
    check_eq(vm.desktop_user, 'tester', "the account of the desktop")
    vm.sh('rm -rf {0}/Desktop {0}/.trash {0}/.desktop-positions {0}/.appdata/files {1}'.format(HOME, OUT), ok=True)
    vm.sh('mkdir -p %s/Desktop %s' % (HOME, OUT), ok=True)
    for name in names:
        if name.endswith('/'):
            vm.sh('mkdir -p "%s/Desktop/%s"' % (HOME, name), ok=True)
        else:
            vm.sh('printf x > "%s/Desktop/%s"' % (HOME, name), ok=True)
    _own(vm)
    # the harness signs in without what a session starts; the desktop is one of those, so sign in again
    vm.sh('session logout', ok=True)
    time.sleep(2)
    vm.sh('session login tester', ok=True)
    vm.wait_text('Trash', timeout=30)
    time.sleep(1)


def _icon(vm, label):
    """The middle of the name under a desktop icon."""
    return vm.wait_text(label, _desktop(vm), timeout=10).center


def _exists(vm, path):
    return vm.sh('test -e "%s" && echo yes || echo no' % path)[1].strip().endswith('yes')


def _there(vm, path, what):
    wait_for(lambda: _exists(vm, path), 8, what=what)


def _gone(vm, path, what):
    wait_for(lambda: not _exists(vm, path), 8, what=what)


def _keys(vm, down, *names):
    for k in names:
        vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': k}}}])
    time.sleep(.2)


def _carry(vm, start, end):
    """Press at `start` and take the pointer to `end`, the button still held."""
    (sx, sy), (ex, ey) = start, end
    vm.move(sx, sy)
    vm.button(True)
    for i in range(1, 11):
        vm.move(sx + (ex - sx) * i // 10, sy + (ey - sy) * i // 10)
    time.sleep(.3)


def _drop(vm):
    vm.button(False)
    time.sleep(.8)


def _drag(vm, start, end, holding=()):
    _carry(vm, start, end)
    # keys go down during the drag: Ctrl at the press would take a selected icon out of the selection
    if holding:
        _keys(vm, True, *holding)
        vm.move(end[0] + 1, end[1])
    _drop(vm)
    _keys(vm, False, *holding)


def _near(vm, label, at):
    """The icon of `label` stands within a cell of `at`."""
    def check_it():
        t = vm.find_text(label, _desktop(vm))
        return t is not None and abs(t.center[0] - at[0]) <= 80 and abs(t.center[1] - at[1]) <= 80
    wait_for(check_it, 8, what="%s to stand near %s" % (label, at))


def _files(vm):
    """A Files window on OUT, started from the dock so that it runs as the desktop's user (a drag never leaves
    its user), and moved to the right so that the desktop's icons stay free."""
    vm.click(*vm.wininfo()[1]['chips'][0][1])               # the pinned Files
    w = vm.wait_window('Files', timeout=30)
    vm.wait_text('Places', w, timeout=20)
    time.sleep(.5)
    vm.click_text('Home', vm.window(pid=w.pid))
    vm.click_text('dragfrom', vm.window(pid=w.pid), double=True)
    vm.wait_text(OUT, vm.window(pid=w.pid), exact=False, timeout=10)
    vm.drag(w.x + w.w // 2, w.y + 10, w.x + w.w // 2 + 200, w.y + 90, steps=8)
    time.sleep(.5)
    return vm.window(pid=w.pid)


def test_own_icons_only_move(vm):
    _setup(vm, 'a.txt', 'b.txt')
    _drag(vm, _icon(vm, 'a.txt'), (420, 340))
    _near(vm, 'a.txt', (420, 340))
    _there(vm, HOME + '/Desktop/a.txt', "a moved icon to keep its file")
    # two selected icons move together
    vm.click(*_icon(vm, 'b.txt'))
    _keys(vm, True, 'ctrl')
    vm.click(*_icon(vm, 'a.txt'))
    _keys(vm, False, 'ctrl')
    _drag(vm, _icon(vm, 'b.txt'), (260, 420))
    _near(vm, 'b.txt', (260, 420))
    wait_for(lambda: _icon(vm, 'a.txt')[0] > 420, 5, what="the other selected icon to move along")
    # Trash is moved about like the others
    _drag(vm, _icon(vm, 'Trash'), (600, 200))
    _near(vm, 'Trash', (600, 200))


def test_onto_a_folder_and_onto_trash(vm):
    _setup(vm, 'box/', 'a.txt', 'b.txt', 'c.txt', 'old.txt')
    _drag(vm, _icon(vm, 'a.txt'), _icon(vm, 'box'))
    _there(vm, HOME + '/Desktop/box/a.txt', "the file to be in the folder")
    _gone(vm, HOME + '/Desktop/a.txt', "the moved file to leave")
    _drag(vm, _icon(vm, 'b.txt'), _icon(vm, 'box'), holding=('ctrl',))
    _there(vm, HOME + '/Desktop/box/b.txt', "the copy to be in the folder")
    _there(vm, HOME + '/Desktop/b.txt', "the copied file to stay")
    _drag(vm, _icon(vm, 'old.txt'), _icon(vm, 'Trash'))
    _gone(vm, HOME + '/Desktop/old.txt', "the file to leave for the Trash")
    _there(vm, HOME + '/.trash/files/old.txt', "the file to be in the Trash")
    # several selected items
    vm.click(*_icon(vm, 'b.txt'))
    _keys(vm, True, 'ctrl')
    vm.click(*_icon(vm, 'c.txt'))
    _keys(vm, False, 'ctrl')
    _drag(vm, _icon(vm, 'c.txt'), _icon(vm, 'Trash'))
    _gone(vm, HOME + '/Desktop/b.txt', "the first selected file to be in the Trash")
    _gone(vm, HOME + '/Desktop/c.txt', "the second selected file to be in the Trash")


def test_refused_drops_escape_and_duplicates(vm):
    _setup(vm, 'box/', 'stay.txt')
    x, y = _icon(vm, 'box')
    _drag(vm, (x, y), (x + 20, y - 10))
    _there(vm, HOME + '/Desktop/box', "the folder to stay")
    _gone(vm, HOME + '/Desktop/box/box', "a folder inside itself")
    _carry(vm, _icon(vm, 'stay.txt'), _icon(vm, 'box'))
    vm.key('esc')
    _drop(vm)
    _there(vm, HOME + '/Desktop/stay.txt', "the file to stay after Esc")
    _gone(vm, HOME + '/Desktop/box/stay.txt', "a cancelled drop")
    _drag(vm, _icon(vm, 'stay.txt'), (420, 340), holding=('ctrl',))
    _there(vm, HOME + '/Desktop/stay (copy).txt', "a second one of the file")
    _near(vm, '(copy).txt', (420, 340))


def test_a_name_that_is_taken_asks(vm):
    _setup(vm, 'box/', 'same.txt')
    vm.sh('printf longer > %s/Desktop/box/same.txt' % HOME, ok=True)
    _own(vm)
    _drag(vm, _icon(vm, 'same.txt'), _icon(vm, 'box'))
    q = vm.wait_window('Files', timeout=20)
    vm.wait_text('Replace same.txt?', q)
    time.sleep(.6)
    vm.click_text('Keep both', q)
    _there(vm, HOME + '/Desktop/box/same (copy).txt', "both files to be kept")
    wait_for(lambda: not [w for w in vm.windows() if w.title == 'Files'], 8, what="the question to close")
    # the desktop goes on as before
    _drag(vm, _icon(vm, 'box'), (420, 340))
    _near(vm, 'box', (420, 340))


def test_from_files_to_the_desktop_and_back(vm):
    _setup(vm, 'keep.txt')
    vm.sh('printf in > %s/in.txt; printf two > %s/two.txt' % (OUT, OUT), ok=True)
    _own(vm)
    w = _files(vm)
    _drag(vm, vm.wait_text('in.txt', w).center, (130, 500))
    # a drop on the desktop raises nothing and leaves the keyboard where it was
    check_eq((_desktop(vm).z, _desktop(vm).focus, vm.window(pid=w.pid).focus), (0, False, True), "the desktop's place and the focus")
    _there(vm, HOME + '/Desktop/in.txt', "the file to arrive on the desktop")
    _gone(vm, OUT + '/in.txt', "the moved file to leave")
    _near(vm, 'in.txt', (130, 500))
    w = vm.window(pid=w.pid)
    _drag(vm, vm.wait_text('two.txt', w).center, (60, 420), holding=('ctrl',))
    _there(vm, HOME + '/Desktop/two.txt', "the copy to arrive on the desktop")
    _there(vm, OUT + '/two.txt', "the copied file to stay")
    _near(vm, 'two.txt', (60, 420))
    w = vm.window(pid=w.pid)
    _drag(vm, _icon(vm, 'keep.txt'), (w.x + w.w - 100, w.y + w.top + w.h - 60))
    _there(vm, OUT + '/keep.txt', "the desktop's file to arrive in Files")
    _gone(vm, HOME + '/Desktop/keep.txt', "the file to leave the desktop")
    vm.close_window(vm.window(pid=w.pid))


def test_hovering_opens_a_folder(vm):
    _setup(vm, 'deep/', 'file.txt')
    _carry(vm, _icon(vm, 'file.txt'), _icon(vm, 'deep'))
    w = vm.wait_window('Files', timeout=20)
    vm.wait_text('Places', w, timeout=20)
    time.sleep(.8)
    w = vm.window(pid=w.pid)
    for i in range(1, 6):
        vm.move(w.x + w.w // 2 + i * 6, w.y + w.top + w.h - 60)
    time.sleep(.4)
    _drop(vm)
    _there(vm, HOME + '/Desktop/deep/file.txt', "the file to be dropped in the opened folder")
    vm.close_window(vm.window(pid=w.pid))


def test_pins_follow_a_folder(vm):
    _setup(vm, 'work/', 'box/')
    vm.sh('mkdir -p {0}/.appdata/files; echo {0}/Desktop/work > {0}/.appdata/files/pins'.format(HOME), ok=True)
    _own(vm)
    vm.click(*_icon(vm, 'work'))
    vm.key('f2')
    vm.type('job\n')
    wait_for(lambda: HOME + '/Desktop/job' in vm.sh('cat %s/.appdata/files/pins' % HOME)[1], 8, what="the pin after a rename")
    time.sleep(1)
    _drag(vm, _icon(vm, 'job'), _icon(vm, 'box'))
    wait_for(lambda: HOME + '/Desktop/box/job' in vm.sh('cat %s/.appdata/files/pins' % HOME)[1], 8, what="the pin after a move")


def test_locking_during_a_drag(vm):
    _setup(vm, 'box/', 'a.txt')
    m = vm.mark()
    vm.send('passwd tester\r')
    for prompt in ('New password: ', 'Retype new password: '):
        vm.expect(prompt, 40, mark=m, what="passwd's prompt")
        m = vm.mark()
        vm.send('unlock-me\r')
    vm.expect(r'updated successfully', 40, mark=m)
    _carry(vm, _icon(vm, 'a.txt'), _icon(vm, 'box'))
    vm.out('session lock')
    time.sleep(1)
    _drop(vm)
    check_in('locked', vm.out('session'), "the session after locking")
    vm.type('unlock-me')
    vm.key('ret')
    wait_for(lambda: vm.out('session').strip().startswith('active'), 10, what="the unlock")
    time.sleep(1)
    _there(vm, HOME + '/Desktop/a.txt', "the file to stay where it was")
    _gone(vm, HOME + '/Desktop/box/a.txt', "a drop behind the lock screen")
    _drag(vm, _icon(vm, 'a.txt'), _icon(vm, 'box'))
    _there(vm, HOME + '/Desktop/box/a.txt', "the desktop to take a drag again")


def test_pictures_of_drags_on_the_desktop(vm):
    """For the design check: a drag over a folder, over Trash and over the empty desktop, light and dark."""
    _setup(vm, 'Work/', 'notes.md', 'photo.png')
    vm.sh('printf x > %s/report.txt' % OUT, ok=True)
    _own(vm)
    w = _files(vm)
    for theme, dark in (('dark', 1), ('light', 0)):
        vm.out('settings set ui.dark %d' % dark)
        time.sleep(2)
        w = vm.window(pid=w.pid)
        source = vm.wait_text('report.txt', w).center
        for name, at in (('folder', _icon(vm, 'Work')), ('trash', _icon(vm, 'Trash')), ('empty', (200, 420))):
            _carry(vm, source, at)
            vm.screendump('desktop-drag-%s-%s' % (name, theme))
            vm.key('esc')
            vm.button(False)
            time.sleep(.6)
        _carry(vm, _icon(vm, 'notes.md'), _icon(vm, 'Work'))
        vm.screendump('desktop-drag-icon-%s' % theme)
        vm.key('esc')
        vm.button(False)
        time.sleep(.6)
    _there(vm, OUT + '/report.txt', "the file to stay after Esc")
    vm.close_window(vm.window(pid=w.pid))


for _test in (test_own_icons_only_move, test_onto_a_folder_and_onto_trash, test_refused_drops_escape_and_duplicates,
              test_a_name_that_is_taken_asks, test_from_files_to_the_desktop_and_back, test_hovering_opens_a_folder,
              test_pins_follow_a_folder, test_locking_during_a_drag, test_pictures_of_drags_on_the_desktop):
    _test.timeout = 180
