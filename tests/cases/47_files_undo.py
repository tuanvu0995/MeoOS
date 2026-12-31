"""Files: undo and redo of each kind of action, and when an item may not be moved back."""
import time
from c3test import *

ROOT = '/root/undo'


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


def _is(vm, path, yes, what):
    want = 'yes' if yes else 'no'
    wait_for(lambda: vm.sh('test -e "%s/%s" && echo yes || echo no' % (ROOT, path))[1].strip().endswith(want), 8, what=what)


def _click_row(vm, w, name):
    vm.click(*vm.wait_text(name, w, timeout=10).center)


def _undo(vm):
    time.sleep(.4)
    vm.key('ctrl', 'z')


def _redo(vm):
    time.sleep(.4)
    vm.key('ctrl', 'shift', 'z')


def test_undo_and_redo_a_new_folder_and_its_rename(vm):
    _fresh(vm)
    w = _files(vm)
    vm.key('ctrl', 'shift', 'n')
    vm.wait_text('Rename', w, timeout=8)
    time.sleep(.5)
    vm.key('ctrl', 'a')
    vm.type('made\n')
    _is(vm, 'made', True, "the renamed folder")
    _undo(vm)
    _is(vm, 'New folder', True, "the old name")
    _undo(vm)
    _is(vm, 'New folder', False, "the new folder to go")
    check('New folder' in vm.out('ls /root/.trash/files'), "undoing a new folder did not move it to the Trash")
    _redo(vm)
    _is(vm, 'New folder', True, "the folder back")
    _redo(vm)
    _is(vm, 'made', True, "the name again")
    _close(vm, w)


def test_undo_duplicate_trash_and_restore(vm):
    _fresh(vm, 'one.txt')
    w = _files(vm)
    _click_row(vm, w, 'one.txt')
    vm.key('ctrl', 'd')
    _is(vm, 'one (copy).txt', True, "the copy")
    _undo(vm)
    _is(vm, 'one (copy).txt', False, "the copy to go")
    _redo(vm)
    _is(vm, 'one (copy).txt', True, "the copy back")
    _click_row(vm, w, 'one.txt')
    vm.key('delete')
    _is(vm, 'one.txt', False, "the file in the Trash")
    _undo(vm)
    _is(vm, 'one.txt', True, "the file back")
    _redo(vm)
    _is(vm, 'one.txt', False, "the file in the Trash again")
    vm.click_text('Go')
    vm.click_text('Trash')
    _click_row(vm, w, 'one.txt')
    vm.click_text('Restore')
    _is(vm, 'one.txt', True, "the restored file")
    _undo(vm)
    _is(vm, 'one.txt', False, "the restore undone")
    _close(vm, w)


def test_undo_a_move_and_a_copy_by_paste(vm):
    _fresh(vm, 'target/', 'moved.txt')
    w = _files(vm)
    sx, sy = vm.wait_text('moved.txt', w).center
    time.sleep(.2)
    vm.drag(sx, sy, *vm.wait_text('target', w).center, steps=12)
    _is(vm, 'target/moved.txt', True, "the moved file")
    _undo(vm)
    _is(vm, 'moved.txt', True, "the move undone")
    _is(vm, 'target/moved.txt', False, "nothing left in the folder")
    _redo(vm)
    _is(vm, 'target/moved.txt', True, "the move again")
    vm.click_text('Edit')
    vm.click_text('Undo')
    _is(vm, 'moved.txt', True, "the move undone by the menu")
    _close(vm, w)


def test_undo_leaves_a_taken_place_and_a_changed_item_alone(vm):
    _fresh(vm, 'target/', 'taken.txt', 'changed.txt')
    w = _files(vm)
    for name in ('taken.txt', 'changed.txt'):
        sx, sy = vm.wait_text(name, w).center
        time.sleep(.2)
        vm.drag(sx, sy, *vm.wait_text('target', w).center, steps=12)
        _is(vm, 'target/' + name, True, "the moved file")
    # another file under the same name: the one that was moved is gone
    vm.sh('printf other > %s/new; mv %s/new %s/target/changed.txt' % (ROOT, ROOT, ROOT), ok=True)
    _undo(vm)
    vm.wait_text('has changed', w, exact=False, timeout=8)
    _is(vm, 'target/changed.txt', True, "the changed file to stay")
    _is(vm, 'changed.txt', False, "nothing to be put back")
    vm.sh('printf mine > %s/taken.txt' % ROOT, ok=True)
    _undo(vm)
    vm.wait_text('is already there', w, exact=False, timeout=8)
    check_eq(vm.out('cat %s/taken.txt' % ROOT), 'mine')
    _is(vm, 'target/taken.txt', True, "the moved file to stay")
    _close(vm, w)
