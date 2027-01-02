"""Show in Files (C3_show_in_files, docs/security/sandbox-design.md): a sandboxed app has Files open at a path it may read,
and is refused everything else. The app is the test program showprobe, installed like any app."""
import shlex
import time
from c3test import *

OWN = '/root/.appdata/showbox'
DOC = '/root/Documents/show-me.txt'
# a name that would end the command line's word and run a command of its own if it were not quoted
ODD = OWN + "/-x 'a'; touch pwned $(touch pwned2).txt"
PATHS = (OWN + '/report.txt',           # 1: a file of its own
         OWN,                           # 2: its own folder
         DOC,                           # 3: a document, open while the permission is taken back
         '/data/apps/showbox/app.elf',  # 4: its own program: it may read it, Files does not show it
         ODD,                           # 5
         OWN + '/gone.txt')             # 6: removed after it was opened


def _setup(vm):
    vm.out('sandbox install showprobe showbox ShowBox')
    vm.sh('mkdir -p %s /root/Documents' % shlex.quote(OWN), ok=True)
    for path in (PATHS[0], DOC, ODD, PATHS[5]):
        vm.sh('echo x > %s' % shlex.quote(path), ok=True)


def _probe(vm, documents=False):
    vm.out('sandbox %s showbox documents root' % ('allow' if documents else 'deny'))
    return vm.launch('showbox ' + ' '.join(shlex.quote(p) for p in PATHS), 'Show probe', timeout=30)


def _answers(vm, mark):
    return [l.split('showprobe: ', 1)[1].strip() for l in vm.since(mark).split('\n') if 'showprobe: ' in l]


def _ask(vm, box, key, expected):
    """Give the probe the focus, type `key`, and compare what it was told."""
    box = vm.window(pid=box.pid)
    vm.click(box.x + box.w // 2, box.y + box.top + 100)    # in its content: no double click of the title
    mark = vm.mark()
    vm.key(key)
    wait_for(lambda: len(_answers(vm, mark)) >= len(expected), 10, what="the answer to %r" % key)
    check_eq(_answers(vm, mark), expected, "the answer to %r" % key)


def _files_windows(vm):
    return [w for w in vm.windows() if w.title.startswith('Files')]


def _shown(vm, box, key, name, listed=True):
    """The path of `key` is shown: one Files window with the file selected (its rename question names it)."""
    before = {w.id for w in _files_windows(vm)}
    _ask(vm, box, key, ['%s ok' % key])
    w = wait_for(lambda: next((w for w in _files_windows(vm) if w.id not in before), None), 15, what="Files")
    vm.wait_text('Places', w, timeout=20)
    if name:
        time.sleep(1)
        vm.key('f2')
        vm.wait_text('Rename', w, timeout=8)
        # once in the question and, unless the list shortens a long name, once in the list
        wait_for(lambda: sum(t.pid == w.pid and t.s == name for t in vm.texts()) >= (2 if listed else 1), 8,
                 what="Files to have %r selected" % name)
        vm.key('esc')
    vm.close_window(vm.window(pid=w.pid))
    wait_for(lambda: not {w.id for w in _files_windows(vm)} - before, 8, what="Files to close")


def test_shows_what_the_app_may_read(vm):
    _setup(vm)
    box = _probe(vm)
    _shown(vm, box, '1', 'report.txt')
    _shown(vm, box, '2', None)
    _shown(vm, box, '5', ODD[len(OWN) + 1:], listed=False)
    for path in ('/root/pwned', '/root/pwned2', '/pwned', '/pwned2', OWN + '/pwned', OWN + '/pwned2'):
        vm.sh('test -e %s' % path, ok=False)
    vm.close_window(vm.window(pid=box.pid))


def test_refuses_what_the_app_may_not_read_now(vm):
    """It holds the files open: the permission, the name and the place are looked at when it asks."""
    _setup(vm)
    box = _probe(vm, documents=True)
    _shown(vm, box, '3', 'show-me.txt')
    vm.out('sandbox deny showbox documents root')
    vm.sh('rm %s' % shlex.quote(PATHS[5]), ok=True)
    for key in '346':
        _ask(vm, box, key, ['%s refused' % key])
    check_eq(_files_windows(vm), [], "a refused call opened Files")
    vm.close_window(vm.window(pid=box.pid))
    box = _probe(vm)                            # without the permission it cannot even open the document
    _ask(vm, box, '3', ['3 -'])
    vm.close_window(vm.window(pid=box.pid))


def test_one_window_for_one_press_and_none_later(vm):
    _setup(vm)
    box = _probe(vm)
    _ask(vm, box, 's', ['1 refused'])           # the key press is too old
    check_eq(_files_windows(vm), [], "a refused call opened Files")
    _ask(vm, box, 't', ['1 ok', '1 refused'])
    w = wait_for(lambda: next(iter(_files_windows(vm)), None), 15, what="Files")
    time.sleep(1)
    check_eq(len(_files_windows(vm)), 1, "Files windows")
    vm.close_window(w)
    vm.close_window(vm.window(pid=box.pid))


def test_refuses_an_app_that_is_not_in_front(vm):
    _setup(vm)
    other = vm.launch('hellogui', timeout=20)
    box = _probe(vm)
    # the two windows apart, so that each can be clicked
    vm.drag(box.x + box.w // 2, box.y + 10, box.x + box.w // 2 + 260, box.y + 250, steps=8)
    box = vm.window(pid=box.pid)
    other = vm.window(pid=other.pid)
    vm.click(box.x + box.w // 2, box.y + box.top + 100)    # in its content: no double click of the title
    mark = vm.mark()
    vm.key('d')
    vm.click(other.x + 40, other.y + 10)
    wait_for(lambda: _answers(vm, mark), 10, what="the delayed answer")
    check_eq(_answers(vm, mark), ['1 refused'], "behind another window")
    check_eq(_files_windows(vm), [], "a refused call opened Files")
    vm.close_window(vm.window(pid=other.pid))
    vm.close_window(vm.window(pid=box.pid))


def test_refuses_while_the_screen_is_locked(vm):
    """Last: the screen stays locked."""
    _setup(vm)
    box = _probe(vm)
    box = vm.window(pid=box.pid)
    vm.click(box.x + box.w // 2, box.y + box.top + 100)    # in its content: no double click of the title
    mark = vm.mark()
    vm.key('d')
    vm.send('session lock\r')
    wait_for(lambda: _answers(vm, mark), 10, what="the delayed answer")
    check_eq(_answers(vm, mark), ['1 refused'], "under the lock screen")
