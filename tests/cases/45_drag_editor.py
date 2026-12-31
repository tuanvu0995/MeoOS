"""Files dragged from Files onto the Editor's window."""
import time
from c3test import *

ROOT = '/root/drop'


def test_files_dropped_on_the_editor_open_in_tabs_and_a_picture_does_not(vm):
    vm.sh('rm -rf %s; mkdir -p %s; printf first > %s/one.txt; printf second > %s/two.txt; printf x > %s/zpic.png'
          % (ROOT, ROOT, ROOT, ROOT, ROOT), ok=True)
    e = vm.launch('editor', 'Editor')
    w = vm.launch('explorer %s' % ROOT, 'Files')
    vm.wait_text('one.txt', w, timeout=20)
    # Files to the right and down, so that a part of the Editor shows beside it
    vm.drag(w.x + w.w // 2, w.y + 10, w.x + w.w // 2 + 260, w.y + 190, steps=8)
    w = vm.window(pid=w.pid)
    e = vm.window(pid=e.pid)
    target = (e.x + 60, e.y + e.top + 60)
    vm.click(*vm.wait_text('one.txt', w).center)
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': 'shift'}}}])
    vm.click(*vm.wait_text('two.txt', w).center)
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': False, 'key': {'type': 'qcode', 'data': 'shift'}}}])
    sx, sy = vm.wait_text('one.txt', w).center
    vm.drag(sx, sy, *target, steps=12)
    vm.wait_text('second', e, timeout=8)
    vm.wait_text('one.txt', e)
    vm.wait_text('two.txt', e)
    # the Editor took the drop and came to the front: raise Files by the part of its title bar beside it
    e = vm.window(pid=e.pid)
    w = vm.window(pid=w.pid)
    vm.click(e.x + e.w + 30, w.y + 10)
    wait_for(lambda: vm.window(pid=w.pid).focus, 6, what="Files to come to the front")
    vm.click(*vm.wait_text('zpic.png', w).center)
    sx, sy = vm.wait_text('zpic.png', w).center
    e = vm.window(pid=e.pid)
    vm.drag(sx, sy, e.x + 60, e.y + e.top + 60, steps=12)
    time.sleep(1.5)
    check(vm.find_text('zpic.png', e) is None, "a picture opened in the Editor")
    vm.sh('test -e %s/one.txt && test -e %s/zpic.png' % (ROOT, ROOT), ok=True)
    vm.close_window(w)
    vm.close_window(e)
