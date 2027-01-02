"""Quick search (docs/ui/search.md): the shortcut opens and closes the box, typing finds apps, settings pages and
files of the signed-in user, Enter opens what is chosen, and the box goes away on Esc, a press outside and lock.
The screenshots are saved in the output folder (C3_OUT) as search-{empty,results,none}-{dark,light}.png."""
import time

from c3test import *

BOX = 'Quick Search'


def _home(vm):
    return '/root' if vm.desktop_user == 'root' else '/home/%s' % vm.desktop_user


def _setup(vm):
    time.sleep(3)
    vm.sign_in()
    home = _home(vm)
    vm.sh('mkdir -p %s/Documents/templates; echo plan > %s/Documents/test-plan.md; echo n > %s/Documents/notes.txt'
          % (home, home, home), ok=True)
    if vm.desktop_user != 'root':
        vm.sh('chown -R %s %s' % (vm.desktop_user, home), ok=True)


def _open(vm, keys=('meta_l', 'spc')):
    vm.key(*keys)
    w = vm.wait_window(BOX, timeout=30)
    wait_for(lambda: vm.window(BOX).focus, 8, what="the box to take the keyboard")
    time.sleep(.3)                                      # the field is drawn and has the keyboard
    return w


def _closed(vm):
    vm.wait_no_window(BOX, timeout=10)
    wait_for(lambda: 'search' not in vm.out('ps').split(), 10, what="the box's process to end")


def test_shortcuts_open_and_close(vm):
    _setup(vm)
    for keys in (('meta_l', 'spc'), ('ctrl', 'alt', 'spc')):
        w = _open(vm, keys)
        check_eq((w.w, w.y), (480, 144), "width and top of the box")
        vm.key(*keys)
        _closed(vm)
    _open(vm)
    vm.key('esc')
    _closed(vm)
    _open(vm)
    vm.click(20, 500)                                   # a press outside of the box
    _closed(vm)


def test_states_in_both_themes(vm):
    for theme, dark in (('dark', 1), ('light', 0)):
        vm.sh('settings set ui.dark %d' % dark, ok=True)
        time.sleep(1)
        w = _open(vm)
        wait_for(lambda: vm.window(BOX).h < 40, 5, what="the field alone")
        vm.screendump('search-empty-%s' % theme)
        vm.type('te')
        for label in ('test-plan.md', 'templates', '~/Documents', 'Terminal'):
            vm.wait_text(label, w, timeout=15)
        vm.screendump('search-results-%s' % theme)
        vm.type('qzx')
        vm.wait_text('No results', w, timeout=15)
        vm.screendump('search-none-%s' % theme)
        vm.key('esc')
        _closed(vm)


def test_enter_opens_a_file(vm):
    w = _open(vm)
    vm.type('test-plan')
    vm.wait_text('test-plan.md', w, timeout=15)
    vm.key('ret')
    _closed(vm)
    opened = vm.wait_window('test-plan.md', timeout=60)
    vm.close_window(opened)


def test_ctrl_enter_shows_the_folder(vm):
    w = _open(vm)
    vm.type('notes.txt')
    vm.wait_text('notes.txt', w, timeout=15)
    vm.key('ctrl', 'ret')
    _closed(vm)
    files = vm.wait_window('Files', timeout=60)
    vm.wait_text('test-plan.md', files, timeout=15)
    vm.close_window(files)


def test_enter_opens_a_settings_page_and_an_app(vm):
    w = _open(vm)
    vm.type('updates')
    vm.wait_text('Settings', w, timeout=15)
    vm.key('ret')
    _closed(vm)
    settings = vm.wait_window('System Settings', timeout=60)
    vm.close_window(settings)
    w = _open(vm)
    vm.type('task man')
    vm.wait_text('Task Manager', w, timeout=15)
    vm.key('ret')
    _closed(vm)
    vm.close_window(vm.wait_window('Task Manager', timeout=60))


def test_locking_closes_the_box_and_the_shortcut_waits(vm):
    _open(vm)
    vm.key('meta_l', 'l')
    wait_for(lambda: 'locked' in vm.out('session'), 8, what="the screen to lock")
    _closed(vm)
    vm.key('meta_l', 'spc')
    time.sleep(2)
    check(vm.window(BOX) is None, "the box opened behind the lock screen")
