"""The pointer lock (sdk/include/win.h, win_set_pointer_lock): only after a real click in the focused window; then the
pointer stays and is hidden, the moves come as WIN_EV_RAW_MOTION; Esc and focus loss end it. The test program is
user/tests/ptrlock.c (TESTS=1)."""
import time
from c3test import *


def _lines(vm, mark):
    return [l.split('ptrlock: ', 1)[1].strip() for l in vm.since(mark).split('\n') if 'ptrlock: ' in l]


def _start(vm):
    vm.sign_in()
    mark = vm.mark()
    w = vm.launch('ptrlock', 'ptrlock', timeout=20)
    wait_for(lambda: any(l.startswith('without a click') for l in _lines(vm, mark)), 8, what="the first request")
    check(_lines(vm, mark)[0] == 'without a click -1', "a lock without a click: %s" % _lines(vm, mark))
    x, y = w.x + w.w // 2, w.y + w.h // 2
    vm.click(x, y)
    wait_for(lambda: 'after a click 0' in _lines(vm, mark), 8, what="the lock after a click")
    return mark, x, y


def test_moves_come_raw_and_the_pointer_stays(vm):
    mark, x, y = _start(vm)
    for dx in (40, 80, 120):
        vm.move(x + dx, y + dx // 2)
    time.sleep(0.5)
    check(vm.wininfo()[1]['pointer'] == (x, y), "the pointer moved while locked: %s" % (vm.wininfo()[1]['pointer'],))
    vm.key('esc')
    end = wait_for(lambda: [l for l in _lines(vm, mark) if l.startswith('ended')], 8, what="Esc to end the lock")
    check(end[0].startswith('ended, moved 120 60 in'),
          "the moves: %s" % end[0])
    check('a pointer move while locked' not in _lines(vm, mark), "a pointer move came while locked")
    vm.move(x + 10, y + 10)
    wait_for(lambda: vm.wininfo()[1]['pointer'] == (x + 10, y + 10), 3, what="the pointer to move again")


def test_focus_loss_ends_it(vm):
    mark, x, y = _start(vm)
    vm.sh('hellogui &')
    wait_for(lambda: [l for l in _lines(vm, mark) if l.startswith('ended')], 10, what="a new window to end the lock")
