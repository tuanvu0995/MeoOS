"""One instance per app (docs/apps/apps.md, "One instance"): the Start menu brings a running app forward and hands it
the argument; Terminal, Files and Editor may run several times, but Editor shows one file in one window."""
import re
import time
from c3test import *


def _start(vm, name):
    """Start an app from the Start menu: its search field, then Enter. (The menu's labels are not clicked: a
    running app shows the same words in the bar.)"""
    vm.click(*vm.wininfo()[1]['start'])
    vm.type(name.lower())
    vm.key('ret')
    check_eq(vm.wininfo()[1]['popup'], POPUP_NONE, "the menu did not start %r" % name)


def _of(vm, text):
    """The windows whose title contains `text`."""
    return [w for w in vm.windows() if text.lower() in w.title.lower()]


def _close_all(vm):
    """Close every window, the one in front first: a covered close button cannot be clicked."""
    while vm.windows():
        w = vm.windows()[-1]
        vm.close_window(w)
        wait_for(lambda: all(x.id != w.id for x in vm.windows()), 8, what="window %d to close" % w.id)


def test_second_start_raises_and_restores(vm):
    _start(vm, 'Task Manager')
    w = vm.wait_window('Task Manager')
    _start(vm, 'Task Manager')
    time.sleep(1.0)
    check_eq([x.pid for x in _of(vm, 'Task Manager')], [w.pid], "one Task Manager after two starts")
    vm.click(*vm.window(pid=w.pid).minimize)
    wait_for(lambda: vm.window(pid=w.pid).minimized, 3, what="the window to be minimized")
    _start(vm, 'Task Manager')
    wait_for(lambda: (lambda x: not x.minimized and x.focus)(vm.window(pid=w.pid)), 3, what="the window restored")
    check_eq(len(_of(vm, 'Task Manager')), 1, "windows")
    _close_all(vm)


def test_two_starts_before_the_window_exists(vm):
    _start(vm, 'Task Manager')
    _start(vm, 'Task Manager')                  # at once: the first one has most likely no window yet
    vm.wait_window('Task Manager')
    time.sleep(2.0)
    check_eq(len(_of(vm, 'Task Manager')), 1, "one Task Manager after two quick starts")
    _close_all(vm)


def test_an_app_started_from_a_shell_counts(vm):
    w = vm.launch('taskmgr', 'Task Manager')    # no win_launch: known by its window alone
    check_eq(_launch(vm, 'taskmgr'), [w.pid], "the running one is used (the same user as the shell)")
    time.sleep(1.0)
    check_eq([x.pid for x in _of(vm, 'Task Manager')], [w.pid], "one Task Manager")
    _close_all(vm)


def test_terminal_and_files_run_several_times(vm):
    for title in ('Terminal', 'Files'):
        _start(vm, title)
        vm.wait_window(title)
        _start(vm, title)
        wait_for(lambda: len(_of(vm, title)) == 2, 8, what="two %s windows" % title)
        check_eq(len({w.pid for w in _of(vm, title)}), 2, "two processes")
        _close_all(vm)


def test_the_editor_is_one_window_with_a_tab_for_each_file(vm):
    vm.out('mkdir -p /root/si && echo alpha > /root/si/a.txt && echo bravo > /root/si/b.txt && echo third > /root/si/c.txt')
    files = vm.launch('explorer /root/si', 'Files')
    vm.click_text('a.txt', files, double=True)
    w = vm.wait_window('a.txt')

    def open_from_files(name):
        vm.click(*vm.window(pid=files.pid).grip)        # Files in front again
        vm.click_text(name, files, double=True)
        wait_for(lambda: vm.window(pid=w.pid).focus and name in vm.window(pid=w.pid).title, 8,
                 what="the Editor in front with %s" % name)
        check_eq(len(_of(vm, '.txt')), 1, "windows")

    open_from_files('a.txt')                            # open already: raised
    open_from_files('b.txt')                            # a second tab
    check(vm.wait_text('a.txt', w), "no tab of the first file")
    open_from_files('a.txt')                            # back to its tab
    check(vm.wait_text('alpha', w), "the tab of a.txt does not show its text")
    for item, name in (('Next tab', 'b.txt'), ('Previous tab', 'a.txt')):      # the View menu steps through them
        vm.click_text('View', exact=True)
        vm.click_text(item)
        wait_for(lambda: name in vm.window(pid=w.pid).title, 8, what="%s to show %s" % (item, name))
    # a relative name means the same file: from a shell in that folder, the same tab
    vm.out('cd /root/si')
    check_eq(_launch(vm, 'editor b.txt')[0], w.pid, "handed to the running Editor")
    wait_for(lambda: 'b.txt' in vm.window(pid=w.pid).title, 8, what="the tab of b.txt")
    check_eq(len([t for t in vm.texts() if t.s == 'b.txt' and t.pid == w.pid]), 1, "tabs of b.txt")
    vm.out('cd /')
    # what arrives while a question is up waits for the answer
    vm.click(*vm.wait_text('bravo', w).center)
    vm.type('x')
    vm.click(*vm.window(pid=w.pid).close)
    vm.wait_text('Save changes to ', w, exact=False)
    _launch(vm, 'editor /root/si/c.txt')
    time.sleep(1.0)
    check('c.txt' not in vm.window(pid=w.pid).title, "a file opened under a question")
    vm.click_text('Cancel', w)
    wait_for(lambda: 'c.txt' in vm.window(pid=w.pid).title, 8, what="the file that waited")
    check(vm.wait_text('b.txt *', w), "the unsaved tab is gone")
    vm.sh('kill %d' % w.pid)                            # closing would ask about that tab
    vm.wait_no_window(pid=w.pid)
    _close_all(vm)


def test_save_as_onto_a_file_of_another_tab(vm):
    """A tab without changes goes; one with changes keeps the file from being written."""
    vm.out('mkdir -p /root/si && echo alpha > /root/si/a.txt && echo bravo > /root/si/b.txt')
    pid = _launch(vm, 'editor /root/si/a.txt /root/si/b.txt')[0]
    w = wait_for(lambda: vm.window('b.txt'), 20, what="both files open")

    def save_as(name):
        vm.key('ctrl', 'shift', 's')
        vm.wait_text('Cancel', timeout=30)
        time.sleep(.5)                              # the chooser takes no input for its first 300 ms
        vm.key('ctrl', 'a')
        vm.type(name)
        vm.key('ret')
        vm.wait_text('Replace %s?' % name, timeout=10)
        vm.click_text('Replace')
        time.sleep(1.0)

    # a.txt has changes: it is not written from b.txt's tab
    vm.key('ctrl', 'pgup')
    vm.click(*vm.wait_text('alpha', w).center)
    vm.type('x')
    vm.key('ctrl', 'pgdn')
    save_as('a.txt')
    check(vm.wait_text('a.txt is open in another tab', w), "no word of why it was not saved")
    check_eq(vm.out('cat /root/si/a.txt'), 'alpha\n', "the file of the unsaved tab was written")
    # saved there first, the tab holds nothing of its own and goes
    vm.key('ctrl', 'pgup')
    vm.key('ctrl', 's')
    time.sleep(.5)
    vm.key('ctrl', 'pgdn')
    save_as('a.txt')
    check_eq(vm.out('cat /root/si/a.txt'), 'bravo\n', "saved over the other file")
    check_eq(vm.window(pid=pid).title, 'a.txt', "the front tab's name")
    check(not vm.has_text('b.txt', w), "a tab is left")
    _close_all(vm)


def _launch(vm, *lines):
    """What win_launch() returns for each line, the calls made back to back (test hook `winlaunch`)."""
    out = vm.out('winlaunch ' + ' '.join('"%s"' % x for x in lines))
    return [int(x) for x in re.findall(r'launched (-?\d+)', out)]


def _tasks_named(vm, name):
    return [pid for pid, n in vm.tasks().items() if n == name]


def test_an_argument_reaches_the_running_instance(vm):
    w = vm.launch('prefs', 'System Settings')
    vm.wait_text('Search settings', w, timeout=20)
    check(not vm.has_text('Add user', w, exact=False), "the Users page is shown before it was asked for")
    check_eq(_launch(vm, 'prefs users'), [w.pid], "handed to the running instance")
    wait_for(lambda: vm.has_text('Add user', w, exact=False), 8, what="the Users page")
    check_eq(len(_of(vm, 'System Settings')), 1, "windows")
    _close_all(vm)


def test_an_argument_reaches_an_instance_that_has_no_window_yet(vm):
    first, second = _launch(vm, 'prefs', 'prefs users')
    check_eq(second, first, "the second launch went to the starting instance")
    w = vm.wait_window('System Settings')
    wait_for(lambda: vm.has_text('Add user', w, exact=False), 20, what="the Users page")
    check_eq(_tasks_named(vm, 'prefs'), [first], "one prefs")
    _close_all(vm)


def test_a_relative_path_is_the_callers(vm):
    vm.out('mkdir -p /root/si && echo junk-junk-junk > /root/si/bad.c3pkg')
    w = vm.launch('software', 'Software')       # its folder is /
    vm.out('cd /root/si')
    check_eq(_launch(vm, 'software bad.c3pkg'), [w.pid], "handed to the running instance")
    check(vm.wait_text('Could not install bad.c3pkg', w, timeout=8, exact=False), "no answer about the package")
    check(vm.has_text('not a valid package', exact=False),
          "the file was looked for in the wrong folder: %s" % [t.s for t in vm.texts()])
    vm.key('ret')                               # the message's button
    wait_for(lambda: len(vm.windows()) == 1, 5, what="the message to close")
    vm.out('cd /')
    _close_all(vm)


def test_a_starting_instance_that_is_killed_is_forgotten(vm):
    # permd never opens a window unless it is asked a question, so it stays "starting" until it ends
    vm.out('notify clear')
    pids = _launch(vm, *['permd'] + ['permd x'] * 5)
    first = pids[0]
    check_eq(pids, [first] * 5 + [-1], "4 arguments can wait, the fifth is refused")
    vm.out('kill %d' % first)
    # what waited for it is reported, by the timer: nothing else is launched
    wait_for(lambda: 'Could not open' in vm.out('notify list'), 6, what="a notification about the lost argument")
    # The task number is used again at once, so the pid tells nothing. A new instance can take 4 arguments again;
    # the dead one had no room left.
    again = _launch(vm, 'permd x')[0]
    check(again > 0 and again in _tasks_named(vm, 'permd'), "no new instance: %d" % again)
