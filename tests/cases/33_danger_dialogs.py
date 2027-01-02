"""The rule of a dialog whose button destroys something (docs/ui/ui-guide.md, "Keyboard focus"): the focus starts
on Cancel, Enter never presses the red button, not even with the ring on it, and Space presses what has the
ring. Delete permanently and Empty Trash of Files; the Replace question of the file chooser is the same dialog."""
import time

from c3test import *


def _files(vm, folder):
    w = vm.launch('explorer %s' % folder, 'Files', timeout=60)
    time.sleep(.5)
    return w


def _asked(vm, question):
    vm.wait_text(question, timeout=10)
    time.sleep(.5)                                               # a dialog takes nothing when it has just opened


def _closed(vm, question):
    wait_for(lambda: vm.find_text(question) is None, 6, what="the dialog to close")


def test_delete_permanently(vm):
    time.sleep(3)
    vm.sh('mkdir -p /root/dd; echo x > /root/dd/victim.txt')
    w = _files(vm, '/root/dd')
    for keys in (['ret'], ['tab', 'ret']):                       # on Cancel, then with the ring on Delete
        vm.click_text('victim.txt', w)
        vm.key('shift', 'delete')
        _asked(vm, 'This cannot be undone.')
        for k in keys:
            vm.key(k)
        _closed(vm, 'This cannot be undone.')
        check_eq(vm.sh('test -f /root/dd/victim.txt')[0], 0, "Enter deleted the file (%s)" % ' '.join(keys))
    vm.click_text('victim.txt', w)
    vm.key('shift', 'delete')
    _asked(vm, 'This cannot be undone.')
    vm.key('tab')
    vm.key('spc')
    wait_for(lambda: vm.sh('test -f /root/dd/victim.txt')[0] != 0, 6, what="Space on Delete to delete")
    vm.close_all_windows()


def test_empty_trash(vm):
    vm.sh('echo y > /root/dd/gone.txt')
    w = _files(vm, '/root/dd')
    vm.click_text('gone.txt', w)
    vm.key('delete')                                             # to the Trash
    wait_for(lambda: vm.sh('test -f /root/dd/gone.txt')[0] != 0, 6, what="the file to leave for the Trash")
    vm.click_text('Trash', w)
    w = vm.window('Files')
    vm.wait_text('gone.txt', w)
    for keys in (['ret'], ['tab', 'ret']):
        vm.click_text('Empty Trash', w)
        _asked(vm, 'Empty Trash?')
        for k in keys:
            vm.key(k)
        _closed(vm, 'Empty Trash?')
        check(vm.wait_text('gone.txt', w), "Enter emptied the Trash (%s)" % ' '.join(keys))
    vm.click_text('Empty Trash', w)
    _asked(vm, 'Empty Trash?')
    vm.key('tab')
    vm.key('spc')
    wait_for(lambda: vm.find_text('gone.txt', w) is None, 8, what="Space on the red button to empty the Trash")
    vm.close_all_windows()
