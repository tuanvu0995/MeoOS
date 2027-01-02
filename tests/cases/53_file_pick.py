"""The Open dialog of a sandboxed app (sdk/include/filepick.h, docs/security/sandbox-design.md "A file the user picks"): the app
gets the chosen file read-only and its name, never a path, and every other end of the dialog is a cancel. The app
is the test program pickprobe, installed like any app, without any permission."""
import time
from c3test import *

DOCS = '/home/tester/Documents'     # the signed-in user's (vm.sign_in)
NOTE = 'pick-me.txt'
SUB = 'film.srt'


def _setup(vm):
    vm.out('sandbox install pickprobe pickbox PickBox')
    vm.sign_in()
    vm.sh('mkdir -p %s' % DOCS, ok=True)
    vm.sh('echo contents-of-note > %s/%s' % (DOCS, NOTE), ok=True)
    vm.sh('echo contents-of-sub > %s/%s' % (DOCS, SUB), ok=True)
    return vm.launch('pickbox', 'Pick probe', timeout=30)


def _answers(vm, mark):
    return [l.split('pickprobe: ', 1)[1].strip() for l in vm.since(mark).split('\n') if 'pickprobe: ' in l]


def _expect(vm, mark, expected):
    wait_for(lambda: len(_answers(vm, mark)) >= len(expected), 15, what='the answers %r' % expected)
    check_eq(_answers(vm, mark), expected, 'what the app was told')


def _press(vm, box, key):
    """Give the probe the focus and type `key`; the mark from before it."""
    box = vm.window(pid=box.pid)
    vm.click(box.x + box.w // 2, box.y + box.top + 100)
    mark = vm.mark()
    vm.key(key)
    return mark


def _dialog(vm, box, key='o'):
    mark = _press(vm, box, key)
    dialog = vm.wait_window(title='Open for PickBox', timeout=20)
    vm.wait_text('Cancel', dialog, timeout=20)
    time.sleep(0.5)                                 # it takes no input for its first 300 ms
    return mark, dialog


def _gone(vm, dialog):
    vm.wait_no_window(title=dialog.title, timeout=10)


def test_gives_the_chosen_file_read_only_without_a_path(vm):
    box = _setup(vm)
    mark, dialog = _dialog(vm, box)
    vm.click_text(NOTE, dialog, double=True)
    _expect(vm, mark, ['asked', 'chosen name=%s path=[] text=contents-of-note read-only' % NOTE])
    _gone(vm, dialog)
    vm.sh('grep -q contents-of-note %s/%s' % (DOCS, NOTE), ok=True)
    vm.close_window(vm.window(pid=box.pid))


def test_lists_the_apps_endings_and_not_its_words(vm):
    box = _setup(vm)
    mark, dialog = _dialog(vm, box, 'f')
    vm.wait_text('*.srt', dialog)
    check(vm.has_text(SUB, dialog), 'the file of the asked ending is listed')
    check(not vm.has_text(NOTE, dialog), 'another file is left out')
    check(not vm.has_text('Sign in to MeoOS', dialog), 'the app may not word the dialog')
    vm.click_text(SUB, dialog, double=True)
    _expect(vm, mark, ['asked', 'chosen name=%s path=[] text=contents-of-sub read-only' % SUB])
    vm.close_window(vm.window(pid=box.pid))


def test_every_other_end_is_a_cancel(vm):
    box = _setup(vm)
    mark, dialog = _dialog(vm, box)
    vm.key('esc')
    _expect(vm, mark, ['asked', 'cancelled'])
    _gone(vm, dialog)
    mark, dialog = _dialog(vm, box)
    vm.sh('kill %d' % dialog.pid, ok=True)           # a chooser that dies without an answer
    _expect(vm, mark, ['asked', 'cancelled'])
    _gone(vm, dialog)
    vm.close_window(vm.window(pid=box.pid))


def test_refuses_what_is_not_the_moment(vm):
    box = _setup(vm)
    mark = _press(vm, box, 's')                     # the key press is too old
    _expect(vm, mark, ['refused 1'])
    mark = _press(vm, box, 'b')                     # one dialog at a time
    dialog = vm.wait_window(title='Open for PickBox', timeout=20)
    _expect(vm, mark, ['asked', 'refused 16'])
    vm.sh('kill %d' % box.pid, ok=True)             # the asker goes: so does its dialog
    _gone(vm, dialog)


def _to_root(vm, dialog):
    """From the user's documents up to "/"."""
    for _ in range(DOCS.count('/')):
        vm.key('backspace')
        time.sleep(0.3)
    vm.wait_text('etc', dialog)


def test_refuses_a_device_and_a_closed_place(vm):
    box = _setup(vm)
    mark = _press(vm, box, 'b')                     # "All files"; its second request is refused
    dialog = vm.wait_window(title='Open for PickBox', timeout=20)
    vm.wait_text('Cancel', dialog, timeout=20)
    time.sleep(0.5)
    _to_root(vm, dialog)
    vm.click_text('dev', dialog, double=True)
    vm.wait_text('null', dialog)
    vm.click_text('null', dialog, double=True)
    vm.wait_text('Cannot open', dialog)             # /dev gives no plain file: the dialog says so and stays
    vm.click_text('OK')
    time.sleep(0.5)
    time.sleep(0.3)
    _to_root(vm, dialog)
    vm.click_text('etc', dialog, double=True)
    vm.wait_text('hostname', dialog)
    vm.click_text('hostname', dialog, double=True)  # the user may read it; no app is given it
    _expect(vm, mark, ['asked', 'refused 16', 'cancelled'])
    _gone(vm, dialog)
    vm.close_window(vm.window(pid=box.pid))


def test_the_window_under_the_dialog_cannot_be_minimised(vm):
    box = _setup(vm)
    mark, dialog = _dialog(vm, box)
    vm.key('meta_l', 'shift', 'd')                  # show the desktop
    time.sleep(1.0)
    check(not vm.window(pid=box.pid).minimized, 'the asking window stays')
    vm.key('esc')
    _expect(vm, mark, ['asked', 'cancelled'])
    vm.close_window(vm.window(pid=box.pid))


def test_a_logout_cancels(vm):
    box = _setup(vm)
    _dialog(vm, box)
    vm.send('session logout\r')
    wait_for(lambda: 'filechooser' not in vm.out('ps'), 15, what='the chooser to end')


def test_a_lock_cancels(vm):
    """Last: the screen stays locked."""
    box = _setup(vm)
    mark, dialog = _dialog(vm, box)
    vm.send('session lock\r')
    _expect(vm, mark, ['asked', 'cancelled'])
    wait_for(lambda: 'filechooser' not in vm.out('ps'), 10, what='the chooser to end')
