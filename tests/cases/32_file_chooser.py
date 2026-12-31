"""The file chooser (meokit::chooser, the program filechooser) with Editor as the asking app, everything as an
ordinary user: open, save under a new name, replace, cancel, a killed chooser, Editor closed while it is open,
and the asking window taking no input meanwhile."""
import time

from c3test import *

# the account the harness signs in on the desktop where root may not (vm.sign_in)
USER = 'tester'
HOME = '/home/tester'
DOCS = HOME + '/Documents'


def _setup(vm):
    time.sleep(3)
    vm.sign_in()
    check_eq(vm.desktop_user, USER, "who is signed in on the desktop")
    vm.sh('mkdir -p %s; echo "first line" > %s/notes.txt; echo other > %s/other.txt; chown -R %s %s' % (DOCS, DOCS, DOCS, USER, HOME))


def _editor(vm):
    """Editor as the signed-in user: started from the user's own Files, as a user does."""
    old = vm.window('Editor') or vm.window('notes.txt')
    if old:
        return old
    files = vm.window('Files')
    if not files:
        vm.click(*vm.wininfo()[1]['chips'][0][1])               # the pinned Files
        files = vm.wait_window('Files', timeout=60)
        vm.click_text('Documents', files, nth=0, double=True)
    vm.click_text('notes.txt', files, double=True)
    return vm.wait_window('notes.txt', timeout=60)


def _chooser(vm, title):
    w = vm.wait_window(title, timeout=30)
    vm.wait_text('Cancel', w, timeout=15)
    time.sleep(.5)                                               # past the 300 ms in which it takes nothing
    return w


def _chips(vm):
    return len(vm.wininfo()[1]['chips'])


def _gone(vm, title):
    vm.wait_no_window(title, timeout=10)
    wait_for(lambda: 'filechooser' not in vm.out('ps'), 10, what="the chooser's process to end")


def test_open_takes_a_file_and_blocks_the_asker(vm):
    _setup(vm)
    w = _editor(vm)
    chips = _chips(vm)
    vm.key('ctrl', 'o')
    c = _chooser(vm, 'Open')
    check(c.focus, "the chooser does not have the keyboard")
    check_eq(_chips(vm), chips, "a chip for the chooser in the bar")
    check('filechooser' in vm.out('ps'), "the chooser is not a process of its own")
    # a press on the asking window: nothing happens there, and the chooser stays in front
    vm.click(w.x + 12, w.y + w.top + w.h - 40)
    vm.type('zzz')
    time.sleep(.5)
    check(vm.find_text('first linezzz', w) is None and vm.window('Editor *') is None, "the asking window took input")
    check(vm.window(pid=c.pid).focus, "the chooser lost the keyboard to the window under it")
    c = vm.window(pid=c.pid)
    vm.click_text('other.txt', c, double=True)
    _gone(vm, 'Open')
    check(vm.wait_window('other.txt'), "the chosen file was not loaded")


def test_cancel_leaves_the_document(vm):
    w = vm.window('other.txt')
    vm.click(*w.grip)
    vm.key('ctrl', 'o')
    _chooser(vm, 'Open')
    vm.key('esc')
    _gone(vm, 'Open')
    check(vm.window('other.txt').focus, "Editor did not get the keyboard back")


def test_save_as_a_new_name_and_replace(vm):
    w = vm.window('other.txt')
    vm.key('ctrl', 'shift', 's')
    c = _chooser(vm, 'Save as')
    vm.key('ctrl', 'a')
    vm.type('plan.txt')
    vm.key('ret')
    _gone(vm, 'Save as')
    wait_for(lambda: vm.sh('test -f %s/plan.txt' % DOCS)[0] == 0, 5, what="the new file")
    check_in(USER, vm.out('ls -l %s/plan.txt' % DOCS), "the owner of the saved file")
    # the name of a file that is there: asked first, with Cancel focused
    vm.key('ctrl', 'shift', 's')
    c = _chooser(vm, 'Save as')
    vm.key('ctrl', 'a')
    vm.type('notes.txt')
    vm.key('ret')
    vm.wait_text('Replace notes.txt?', timeout=10)
    time.sleep(.5)
    vm.key('ret')
    wait_for(lambda: vm.find_text('Replace notes.txt?') is None, 6, what="the question to close")
    check(vm.window('Save as'), "Cancel closed the chooser")
    check_eq(vm.out('cat %s/notes.txt' % DOCS), 'first line\n', "Cancel replaced the file")
    vm.key('ret')                                                # still in the name field
    vm.wait_text('Replace notes.txt?', timeout=10)
    time.sleep(.5)
    vm.click_text('Replace')
    _gone(vm, 'Save as')
    wait_for(lambda: vm.out('cat %s/notes.txt' % DOCS).startswith('other'), 6, what="the file to be replaced")


def test_a_killed_chooser_frees_the_window(vm):
    vm.close_all_windows()
    w = _editor(vm)
    vm.key('ctrl', 'o')
    c = _chooser(vm, 'Open')
    vm.sh('kill %d' % c.pid)
    vm.wait_no_window('Open')
    time.sleep(.5)
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2)
    vm.type('after ')
    wait_for(lambda: vm.window(pid=w.pid).title.endswith('*'), 6, what="Editor to take input again")


def _uncover(vm, c):
    """The chooser covers most of the asking window: drag it down, as a user does to see what is under it."""
    vm.drag(c.x + c.w // 2, c.close[1], c.x + c.w // 2, c.close[1] + 220)
    time.sleep(.5)
    return vm.window(pid=c.pid)


def test_moving_the_asker_moves_the_chooser(vm):
    vm.close_all_windows()
    w = _editor(vm)
    vm.key('ctrl', 'o')
    c = _uncover(vm, _chooser(vm, 'Open'))
    w = vm.window(pid=w.pid)
    grip = (w.x + w.w - 40, w.close[1])
    vm.drag(grip[0], grip[1], grip[0] + 60, grip[1] + 30)
    time.sleep(.5)
    w2, c2 = vm.window(pid=w.pid), vm.window(pid=c.pid)
    check((w2.x, w2.y) != (w.x, w.y), "the window did not move")
    check_eq((c2.x - c.x, c2.y - c.y), (w2.x - w.x, w2.y - w.y), "how far the chooser moved with its window")
    vm.key('esc')
    _gone(vm, 'Open')


def test_closing_the_asker_ends_the_chooser(vm):
    vm.close_all_windows()
    w = _editor(vm)
    vm.key('ctrl', 'o')
    _uncover(vm, _chooser(vm, 'Open'))
    w = vm.window(pid=w.pid)
    vm.click(*w.close)                                           # the title bar still works
    vm.wait_no_window(pid=w.pid, timeout=10)
    _gone(vm, 'Open')
    vm.close_all_windows()


def test_the_chooser_stays_reachable_and_can_be_resized(vm):
    vm.close_all_windows()
    w = _editor(vm)
    vm.key('ctrl', 'o')
    c = _uncover(vm, _chooser(vm, 'Open'))
    w = vm.window(pid=w.pid)
    grip = (w.x + w.w - 40, w.close[1])
    vm.drag(grip[0], grip[1], grip[0], 595)                     # the window to the bottom of the screen
    time.sleep(.5)
    c2 = vm.window(pid=c.pid)
    check(c2.y <= vm.screen[1] - 26, "the chooser's title bar left the screen: %r" % c2)
    vm.click(*c2.maximize)
    time.sleep(.8)
    big = vm.window(pid=c.pid)
    check(big.w > c.w and big.h > c.h, "the chooser was not maximized: %r" % big)
    vm.key('esc')
    _gone(vm, 'Open')
    vm.close_all_windows()
