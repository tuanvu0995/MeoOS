"""System Settings > Keyboard: a shortcut given other keys, the Caps Lock key and key repeat."""
import time
from c3test import *


def _open(vm):
    vm.need_hooks()
    w = vm.launch('prefs Keyboard', 'System Settings')
    vm.wait_text('Repeat held keys', w, timeout=20)
    return w


def _setting(vm, key):
    return vm.out('settings get %s' % key).strip()


def _hold(vm, qcode, seconds):
    def send(down):
        vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': qcode}}}])
    send(True)
    time.sleep(seconds)
    send(False)


def test_a_shortcut_takes_other_keys(vm):
    w = _open(vm)
    vm.screendump('keyboard-typing')
    vm.click_text('Shortcuts', w)
    vm.click_text('Windows', w)
    vm.wait_text('Close window', w)
    vm.click_text('+W', w)
    vm.wait_text('Press keys', w)
    vm.screendump('keyboard-waiting')
    vm.key('meta_l', 'x')                          # Leader+X is every app's cut: refused
    vm.wait_text('Used for editing', w)
    vm.key('meta_l', 'k')
    vm.wait_text('+K', w)
    check_eq(_setting(vm, 'keyboard.shortcuts'), 'close=0:37')
    vm.screendump('keyboard-shortcuts')
    vm.key('meta_l', 'k')                          # the new keys close the window
    vm.wait_no_window('System Settings')
    vm.out('settings set keyboard.shortcuts ""')


def test_caps_lock_as_ctrl_and_repeat_off(vm):
    vm.out('settings set keyboard.caps_lock 1')
    w = _open(vm)
    vm.click_text('Test', w, dx=370)
    vm.type('abc')
    vm.wait_text('abc', w)
    vm.key('caps_lock', 'a')                       # Ctrl+A: select all
    vm.type('z')
    vm.wait_text('z', w)
    vm.out('settings set keyboard.repeat 0')
    vm.key('caps_lock', 'a')
    _hold(vm, 'q', 1.5)
    vm.wait_text('q', w)                           # one, not a row of them
    vm.close_window(w)
    vm.out('settings set keyboard.repeat 1')
    vm.out('settings set keyboard.caps_lock 0')
