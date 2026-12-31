"""Files: Duplicate, Copy path, Open with, and the clipboard over a move by drag."""
import time
from c3test import *

ROOT = '/root/cmds'


def _fresh(vm, *names):
    """A folder of its own for one test: names ending in '/' are folders, the others small files."""
    vm.sh('rm -rf %s /root/.appdata/files; mkdir -p %s' % (ROOT, ROOT), ok=True)
    for name in names:
        if name.endswith('/'):
            vm.sh('mkdir -p %s/%s' % (ROOT, name), ok=True)
        else:
            vm.sh('printf %s > %s/%s' % (name.split('/')[-1], ROOT, name), ok=True)


def _files(vm):
    w = vm.launch('explorer %s' % ROOT, 'Files')
    vm.wait_text('Places', w, timeout=20)
    return w


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what="the window's task to end")


def _there(vm, path, what):
    wait_for(lambda: vm.sh('test -e "%s" && echo yes || echo no' % path)[1].strip().endswith('yes'), 8, what=what)


def _click_row(vm, w, name, button='left'):
    vm.click(*vm.wait_text(name, w, timeout=10).center, button=button)


def _path_field_holds(vm, w, text):
    """Paste into the path field and look for `text` there: what the clipboard holds."""
    vm.key('ctrl', 'l')
    time.sleep(.3)
    vm.key('ctrl', 'a')
    vm.key('ctrl', 'v')
    vm.wait_text(text, w, exact=False, timeout=8)


def test_duplicate_selects_the_copy(vm):
    _fresh(vm, 'one.txt', 'folder/')
    w = _files(vm)
    _click_row(vm, w, 'one.txt')
    vm.key('ctrl', 'd')
    _there(vm, ROOT + '/one (copy).txt', "the copy")
    vm.wait_text('1 selected', w, exact=False, timeout=8)
    check_eq(vm.out('cat "%s/one (copy).txt"' % ROOT), 'one.txt')
    _click_row(vm, w, 'folder')
    vm.click_text('File')
    vm.click_text('Duplicate')
    _there(vm, ROOT + '/folder (copy)', "the folder's copy")
    _close(vm, w)


def test_copy_path_of_the_selection_and_of_the_folder(vm):
    _fresh(vm, 'one.txt')
    w = _files(vm)
    _click_row(vm, w, 'one.txt', button='right')
    vm.click_text('Copy path')
    vm.wait_text('Copied the path', w, timeout=8)
    _path_field_holds(vm, w, ROOT + '/one.txt')
    vm.key('ret')
    vm.wait_text('one.txt', w, timeout=8)
    vm.key('esc')                       # nothing selected
    vm.click_text('Edit')
    vm.click_text('Copy path')
    vm.wait_text('Copied the path', w, timeout=8)
    _path_field_holds(vm, w, ROOT)
    check(vm.find_text(ROOT + '/one.txt', w) is None, "the folder's path was expected")
    _close(vm, w)


def test_open_with_is_a_submenu_for_files_only(vm):
    _fresh(vm, 'one.txt', 'folder/')
    w = _files(vm)
    _click_row(vm, w, 'folder', button='right')
    vm.wait_text('Duplicate', w, timeout=8)
    check(vm.find_text('Open with', w) is None, "a folder offers Open with")
    vm.key('esc')
    _click_row(vm, w, 'one.txt', button='right')
    vm.click_text('Open with')
    vm.click_text('Editor')
    vm.wait_text('Opened one.txt in Editor', w, timeout=8)
    wait_for(lambda: vm.window('Editor') or next((x for x in vm.windows() if 'one.txt' in x.title), None), 10, what="the Editor")
    vm.sh('killall editor', ok=True)
    _close(vm, w)


def test_a_move_by_drag_leaves_the_clipboard(vm):
    _fresh(vm, 'target/', 'kept.txt', 'moved.txt')
    w = _files(vm)
    _click_row(vm, w, 'kept.txt')
    vm.key('ctrl', 'c')
    vm.wait_text('Copied kept.txt', w, timeout=8)
    sx, sy = vm.wait_text('moved.txt', w).center
    time.sleep(.2)
    vm.drag(sx, sy, *vm.wait_text('target', w).center, steps=12)
    _there(vm, ROOT + '/target/moved.txt', "the dragged file in the folder")
    time.sleep(.5)
    _path_field_holds(vm, w, 'kept.txt')
    _close(vm, w)
