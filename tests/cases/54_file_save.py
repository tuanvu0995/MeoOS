"""The Save dialog of a sandboxed app (sdk/include/filepick.h, docs/security/sandbox-design.md "A file the user picks"): the app
writes a new file that takes the chosen name only on commit. The app is the test program pickprobe, installed like
any app, without any permission."""
import time
from c3test import *

HOME = '/home/tester'
DOCS = HOME + '/Documents'
OUT = DOCS + '/out.txt'


def _setup(vm):
    vm.out('sandbox install pickprobe pickbox PickBox')
    vm.sign_in()
    vm.sh('mkdir -p %s' % DOCS, ok=True)
    vm.sh('rm -f %s' % OUT)
    vm.send('su %s\r' % vm.desktop_user)            # the app as the signed-in user, as the desktop starts it
    time.sleep(0.5)
    box = vm.launch('pickbox', 'Pick probe', timeout=30)
    vm.send('exit\r')
    time.sleep(0.5)
    return box


def _answers(vm, mark):
    return [l.split('pickprobe: ', 1)[1].strip() for l in vm.since(mark).split('\n') if 'pickprobe: ' in l]


def _expect(vm, mark, expected):
    wait_for(lambda: len(_answers(vm, mark)) >= len(expected), 15, what='the answers %r' % expected)
    check_eq(_answers(vm, mark), expected, 'what the app was told')


def _dialog(vm, box, key='w'):
    box = vm.window(pid=box.pid)
    vm.click(box.x + box.w // 2, box.y + box.top + 100)
    mark = vm.mark()
    vm.key(key)
    dialog = vm.wait_window(title='Save for PickBox', timeout=20)
    vm.wait_text('Cancel', dialog, timeout=20)
    time.sleep(0.5)                                 # it takes no input for its first 300 ms
    return mark, dialog


def _no_leftover(vm):
    check(not vm.out('ls -a %s' % DOCS).count('.part'), 'no unfinished file is left')


def _old(vm):
    vm.sh('echo old-content > %s' % OUT, ok=True)
    vm.sh('chown %s %s' % (vm.desktop_user, OUT), ok=True)


def test_saves_a_new_file_and_asks_before_replacing(vm):
    box = _setup(vm)
    mark, dialog = _dialog(vm, box)
    vm.key('ret')
    _expect(vm, mark, ['asked', 'saved name=out.txt'])
    check_eq(vm.out('cat %s' % OUT).strip(), 'new-content')
    _no_leftover(vm)
    _old(vm)
    mark, dialog = _dialog(vm, box)
    vm.key('ret')
    vm.wait_text('The old file will be lost.')
    time.sleep(1.0)
    vm.key('esc')                                   # not replaced
    time.sleep(0.3)
    check_eq(vm.out('cat %s' % OUT).strip(), 'old-content')
    check_eq(_answers(vm, mark), ['asked'], 'nothing is answered yet')
    vm.key('ret')                                   # the name field has the keyboard again
    vm.wait_text('The old file will be lost.')
    time.sleep(1.0)                                 # the question takes no input while it is new
    vm.click_text('Replace')
    _expect(vm, mark, ['asked', 'saved name=out.txt'])
    check_eq(vm.out('cat %s' % OUT).strip(), 'new-content')
    check_in(vm.desktop_user, vm.out('ls -l %s' % OUT), "the file is the user's")
    _no_leftover(vm)
    vm.close_window(vm.window(pid=box.pid))


def _question(vm):
    vm.wait_text('The old file will be lost.')
    time.sleep(1.0)                                 # the question takes no input while it is new


def _no_question(vm):
    wait_for(lambda: vm.find_text('The old file will be lost.') is None, 6, what='the question to close')


def test_the_replace_question_has_the_keyboard(vm):
    box = _setup(vm)
    _old(vm)
    mark, dialog = _dialog(vm, box)
    for keys in (['z', 'z', 'ret'], ['esc']):        # letters do nothing; Enter is Cancel, never Replace; so is Esc
        vm.key('ret')
        _question(vm)
        focused = [w for w in vm.windows() if w.focus]
        check(len(focused) == 1 and focused[0].w < dialog.w, 'the question is the active window: %r' % focused)
        for k in keys:
            vm.key(k)
        _no_question(vm)
        check_eq(vm.out('cat %s' % OUT).strip(), 'old-content')
        check_eq(_answers(vm, mark), ['asked'], 'nothing is answered')
    vm.key('ret')                                    # the name field has the keyboard again, its name unchanged
    _question(vm)
    vm.click_text('Replace')
    _expect(vm, mark, ['asked', 'saved name=out.txt'])
    vm.close_window(vm.window(pid=box.pid))


def _part(vm):
    return vm.out('ls -la %s' % DOCS)


def _press(vm, box, key, answer):
    box = vm.window(pid=box.pid)
    vm.click(box.x + box.w // 2, box.y + box.top + 100)
    mark = vm.mark()
    vm.key(key)
    _expect(vm, mark, [answer])


def _hold(vm, box, replace):
    mark, dialog = _dialog(vm, box, 'h')
    vm.key('ret')
    if replace:
        _question(vm)
        vm.click_text('Replace')
    _expect(vm, mark, ['asked', 'holding'])


def test_the_new_file_is_private_until_commit(vm):
    box = _setup(vm)
    _hold(vm, box, False)
    check_in('-rw-------', _part(vm), 'only the owner reads the unfinished file')
    _press(vm, box, 'k', 'saved name=out.txt')
    check_in('-rw-r--r--', vm.out('ls -l %s' % OUT), 'a new file has the usual mode')
    vm.sh('chmod 640 %s' % OUT)
    _hold(vm, box, True)
    check_in('-rw-------', _part(vm), 'also when it replaces a file')
    _press(vm, box, 'k', 'saved name=out.txt')
    check_in('-rw-r-----', vm.out('ls -l %s' % OUT), 'the replaced file keeps its mode')
    _no_leftover(vm)
    vm.close_window(vm.window(pid=box.pid))


def test_a_folder_at_the_name_stops_the_commit(vm):
    box = _setup(vm)
    _old(vm)
    _hold(vm, box, True)
    vm.sh('rm %s && mkdir %s' % (OUT, OUT))
    _press(vm, box, 'k', 'not saved: -21')
    vm.sh('test -d %s' % OUT, ok=True)
    _no_leftover(vm)                                 # the app gave the save up
    vm.sh('rmdir %s' % OUT)
    vm.close_window(vm.window(pid=box.pid))


def test_closing_the_file_gives_the_save_up(vm):
    box = _setup(vm)
    _old(vm)
    for _ in range(10):                              # more than the system holds at a time: each place is freed
        _hold(vm, box, True)
        _press(vm, box, 'x', 'closed')
        _no_leftover(vm)
        _press(vm, box, 'k', 'not saved: -9')
    check_eq(vm.out('cat %s' % OUT).strip(), 'old-content')
    vm.close_window(vm.window(pid=box.pid))


test_closing_the_file_gives_the_save_up.timeout = 180


def test_a_misleading_suggestion_is_refused(vm):
    box = _setup(vm)
    _press(vm, box, 'n', 'refused 8 of 8 names')
    mark, dialog = _dialog(vm, box, 'u')             # through the toolkit the dialog opens with a plain name
    vm.wait_text('Untitled', dialog)
    vm.key('esc')
    _expect(vm, mark, ['asked', 'cancelled'])
    vm.close_window(vm.window(pid=box.pid))


def _replace_with(vm, box, key, answers):
    _old(vm)
    mark, dialog = _dialog(vm, box, key)
    vm.key('ret')
    vm.wait_text('The old file will be lost.')
    time.sleep(1.0)                                 # the question takes no input while it is new
    vm.click_text('Replace')
    _expect(vm, mark, answers)


def test_without_a_commit_the_old_file_stays(vm):
    box = _setup(vm)
    _replace_with(vm, box, 'd', ['asked', 'dropped'])
    check_eq(vm.out('cat %s' % OUT).strip(), 'old-content')
    _no_leftover(vm)
    _replace_with(vm, box, 'c', ['asked', 'ending'])     # the app ends half way
    wait_for(lambda: '.part' not in vm.out('ls -a %s' % DOCS), 10, what='the unfinished file to go')
    check_eq(vm.out('cat %s' % OUT).strip(), 'old-content')


def test_a_closed_place_is_not_written(vm):
    box = _setup(vm)
    mark, dialog = _dialog(vm, box)
    vm.click_text('Home', dialog)
    time.sleep(0.5)
    vm.click_text('out.txt', dialog)                 # the name field
    vm.key('end')
    for _ in range(12):
        vm.key('backspace')
    vm.type('.profile-pick')
    vm.key('ret')                                    # the user's hidden files are closed to every app
    _expect(vm, mark, ['asked', 'cancelled'])
    vm.sh('test -e %s/.profile-pick' % HOME, ok=False)
    vm.close_window(vm.window(pid=box.pid))


def test_a_logout_cancels_a_save(vm):
    box = _setup(vm)
    _old(vm)
    _dialog(vm, box)
    vm.send('session logout\r')
    wait_for(lambda: 'filechooser' not in vm.out('ps'), 15, what='the chooser to end')
    check_eq(vm.out('cat %s' % OUT).strip(), 'old-content')
    _no_leftover(vm)
