"""MacBook Pro 2015 keyboard and trackpad over USB (docs/drivers/usb.md, docs/ui/pointer.md), with a pretend device
(c3test/applefake.py): the Apple path of the USB driver and what the display server makes of the trackpad.

amd64 only: the machine the hardware belongs to."""
import time
from c3test import *
from c3test.applefake import AppleFake

_A = 4          # HID usage of "a"; the letters follow in order
_RET, _SPACE = 0x28, 0x2c


def _setup(vm):
    if vm.arch.SOC != 'qemu-pc':
        raise Skip('the MacBook is a PC')
    if not getattr(vm, 'apple', None):
        vm.apple = AppleFake()
        vm.extra_args = vm.apple.qemu_args()
        vm.stop()
        vm.boot()
    vm.apple.wait_ready()
    return vm.apple


def _pointer(vm):
    return vm.wininfo()[1]['pointer']


def _to_left(vm, pad):
    for _ in range(3):
        pad.glide([(3000, 3000)], -6000, 0, steps=6)
    wait_for(lambda: _pointer(vm)[0] == 0, 3, what='the pointer at the left edge')


def test_driver_takes_keyboard_and_trackpad(vm):
    _setup(vm)
    log = vm.since(0)
    check('[bcm5974] wellspring mode on' in log, 'the trackpad was not switched to finger reports')
    check('[apple-kbd] report protocol, Fn at bit' in log, 'the keyboard is not in report protocol')


def test_one_finger_moves_the_pointer_and_faster_goes_further(vm):
    pad = _setup(vm)
    _to_left(vm, pad)
    pad.glide([(0, 3000)], 1000, 0, steps=50, every=0.02)   # 10 mm in a second
    time.sleep(0.3)
    slow = _pointer(vm)[0]
    _to_left(vm, pad)
    pad.glide([(0, 3000)], 1000, 0, steps=8)                # the same way in a tenth of a second
    time.sleep(0.3)
    fast = _pointer(vm)[0]
    vm.note('10 mm of finger: %d px slowly, %d px fast' % (slow, fast))
    check(0 < slow < fast, 'slow %d px, fast %d px' % (slow, fast))


def test_a_tap_clicks(vm):
    pad = _setup(vm)
    x, y = vm.wininfo()[1]['start']
    vm.move(x, y)                                           # the tablet puts the pointer on the Start button
    pad.tap()
    wait_for(lambda: vm.wininfo()[1]['popup'] == POPUP_START, 3, what='the Start menu after a tap')
    vm.click(500, 400)


def test_typing_on_the_apple_keyboard(vm):
    pad = _setup(vm)
    w = vm.launch('terminal', 'Terminal')
    time.sleep(0.8)
    for c in 'echo apple':
        pad.tap_key(_SPACE if c == ' ' else _A + ord(c) - ord('a'))
    pad.tap_key(0x37, mods=2)                               # shift + "." is ">"
    for c in 'k':
        pad.tap_key(_A + ord(c) - ord('a'))
    pad.tap_key(_RET)
    wait_for(lambda: vm.sh('cat k')[0] == 0 and vm.out('cat k').strip() == 'apple', 8, what='the typed command to run')
    vm.close_window(w)
    vm.wait_no_window(pid=w.pid)


def test_two_fingers_scroll(vm):
    pad = _setup(vm)
    vm.sh('i=0; : > /root/long.txt; while [ $i -lt 200 ]; do echo line$i >> /root/long.txt; i=$((i+1)); done', timeout=30)
    w = vm.launch('editor /root/long.txt', timeout=20)
    time.sleep(0.8)
    vm.move(w.x + w.w // 2, w.y + w.h // 2)
    shown = lambda: {t.s for t in vm.texts() if t.pid == w.pid and t.s.startswith('line')}
    before = shown()
    check('line0' in before, 'the file is not at its start: %s' % sorted(before)[:5])
    pad.glide([(0, 4000), (1500, 4000)], 0, -2500)          # natural scrolling: fingers up, content up
    wait_for(lambda: 'line0' not in shown(), 5, what='the text to scroll')
    vm.screendump('apple-scrolled')
    vm.close_window(w)
    vm.wait_no_window(pid=w.pid)


def test_three_fingers_swipe_up_opens_the_window_switcher(vm):
    pad = _setup(vm)
    a = vm.launch('taskmgr', timeout=20)
    b = vm.launch('editor /root/s.txt', timeout=20)
    time.sleep(0.5)
    img = vm.screendump()
    pad.glide([(-2000, 4000), (0, 4000), (2000, 4000)], 0, -2500)
    time.sleep(1.0)
    after = vm.screendump('apple-switcher')
    middle = lambda i: [i.px(x, y) for x in range(100, 700, 7) for y in range(200, 400, 7)]
    check(middle(img) != middle(after), 'nothing changed in the middle of the screen')
    pad.glide([(-2000, 2000), (0, 2000), (2000, 2000)], 0, 2500)     # down: closes it
    time.sleep(1.0)
    check(middle(vm.screendump()) != middle(after), 'the switcher stayed open')
    for w in (a, b):
        vm.sh('kill %d' % w.pid)
    wait_for(lambda: not vm.windows(), 8, what='all windows to close')
