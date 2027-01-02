"""Each app starts, responds to input, does its job and closes."""
import re
import time
from c3test import *


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what="the app's task to end")


def _dialog(vm, owner):
    """The dialog window of `owner`, once it takes input."""
    d = wait_for(lambda: next((x for x in vm.windows() if x.pid == owner.pid and x.id != owner.id), None), 6,
                 what="the dialog window")
    time.sleep(.5)                                  # a dialog takes no press for a moment after it opens
    return d


def _files_menu(vm, w, item):
    """An entry of the right-click menu of the folder (opened on the empty part under the rows)."""
    vm.click(w.x + w.w - 60, w.y + w.top + w.h - 60, button='right')
    vm.click_text(item, w)


def test_counter(vm):
    w = vm.launch('counter', 'Counter')
    for _ in range(3):
        vm.click_text('+', w)
    check(vm.wait_text('3', w), "three clicks on + should show 3")
    vm.click_text('−', w)
    check(vm.wait_text('2', w), "a click on − should show 2")
    vm.click_text('Count by ten', w)
    vm.click_text('+', w)
    check(vm.wait_text('12', w), "+ with 'Count by ten' should add 10")
    vm.click_text('Reset', w)
    check(vm.wait_text('0', w), "Reset should show 0")
    _close(vm, w)


def test_hello(vm):
    w = vm.launch('hellogui', 'Hello')
    vm.click_text('Say hello', w)
    check(vm.wait_text('Hello, MeoOS!', w), "the greeting")
    _close(vm, w)


def test_files_browse_and_open(vm):
    vm.out('mkdir -p /root/docs/sub; echo first > /root/docs/one.txt; echo second > /root/docs/two.txt')
    w = vm.launch('explorer /root/docs', 'Files')
    for name in ('sub', 'one.txt', 'two.txt'):
        check(vm.wait_text(name, w), "%s is not listed" % name)
    vm.click_text('sub', w, double=True)            # into the folder
    check(vm.wait_text('/root/docs/sub', w), "the path did not change to the folder")
    p = vm.wait_text('/root/docs/sub', w)
    vm.click(p.x - 25, p.y + p.h // 2)              # Up: an icon button, the one left of the path field
    check(vm.wait_text('/root/docs', w), "Up did not return to the parent")
    vm.out('echo third > /root/docs/three.txt')     # a file made elsewhere shows after Refresh
    _files_menu(vm, w, 'Refresh')
    check(vm.wait_text('three.txt', w), "Refresh did not show a new file")
    vm.click_text('one.txt', w, double=True)        # opens in Editor
    te = vm.wait_window('one.txt')
    check(vm.wait_text('first', te), "Editor did not show the file's text")
    vm.sh('kill %d' % te.pid)
    vm.wait_no_window('one.txt')


def _files_new(vm, w, kind):
    """New > kind of the folder's menu; the new item is listed with its name open for typing."""
    vm.click(w.x + w.w - 60, w.y + w.top + w.h - 60, button='right')
    t = vm.wait_text('New', w)
    vm.move(t.x + t.w // 2, t.y + t.h // 2)          # resting on the row opens the submenu
    vm.click_text(kind, w)


def test_files_new_folder_and_file(vm):
    w = vm.window('Files')
    vm.click(*w.grip)
    _files_new(vm, w, 'Folder')
    check(vm.wait_text('New folder', w), "the new folder is not listed")
    check_eq(vm.sh('test -d "/root/docs/New folder"')[0], 0, "the folder exists before it is named")
    vm.type('made-here')                            # the suggested name is selected: typing replaces it
    vm.key('ret')
    check(vm.wait_text('made-here', w), "the new name is not listed")
    check_eq(vm.sh('test -d /root/docs/made-here')[0], 0, "the folder on disk")
    _files_new(vm, w, 'Text file')
    vm.wait_text('New text file.txt', w)
    vm.type('note.txt')                             # the whole name is selected
    vm.key('ret')
    check(vm.wait_text('note.txt', w), "the new file is not listed")
    check_eq(vm.sh('test -f /root/docs/note.txt')[0], 0, "the file on disk")


def test_files_escape_keeps_the_default_name(vm):
    w = vm.window('Files')
    _files_new(vm, w, 'Folder')
    vm.wait_text('New folder', w)
    vm.type('dropped')
    vm.key('esc')
    check(vm.wait_text('New folder', w), "Escape should keep the suggested name")
    check_eq(vm.sh('test -d "/root/docs/New folder"')[0], 0, "the folder under the suggested name")
    check(vm.sh('test -e /root/docs/dropped')[0] != 0, "the typed name must not be used after Escape")


def test_files_rename_and_delete(vm):
    w = vm.window('Files')
    vm.click_text('two.txt', w)
    vm.key('f2')                                    # Rename, in place: the name is selected
    vm.type('renamed.txt')
    vm.key('ret')
    check(vm.wait_text('renamed.txt', w), "the renamed file is not listed")
    check_eq(vm.out('cat /root/docs/renamed.txt'), 'second\n', "content after rename")
    check(vm.sh('test -e /root/docs/two.txt')[0] != 0, "the old name still exists")
    vm.click_text('renamed.txt', w)
    vm.key('delete')                                # Move to Trash: no question
    wait_for(lambda: vm.sh('test -e /root/docs/renamed.txt')[0] != 0, 5, what="the file to go to the Trash")
    # for good: Shift+Del asks, in a window of its own
    vm.click_text('one.txt', w)
    vm.key('shift', 'delete')
    d = _dialog(vm, w)
    vm.key('ret')                                   # the focus starts on Cancel: Enter must not delete
    wait_for(lambda: not any(x.id == d.id for x in vm.windows()), 6, what="Enter to close the delete dialog")
    check_eq(vm.sh('test -e /root/docs/one.txt')[0], 0, "Enter in the delete dialog must keep the file")
    vm.key('shift', 'delete')
    d = _dialog(vm, w)
    vm.click_text('Delete', d)
    wait_for(lambda: vm.sh('test -e /root/docs/one.txt')[0] != 0, 5, what="the file to be deleted")
    _close(vm, w)


def test_editor_type_and_save(vm):
    vm.sh('rm -f /root/typed.txt')
    w = vm.launch('editor /root/typed.txt', 'typed.txt')
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2)     # the text area
    vm.type('first line\nsecond line')
    check(vm.wait_text('second line', w), "typed text is not shown")
    vm.key('ctrl', 's')
    wait_for(lambda: vm.sh('test -f /root/typed.txt')[0] == 0, 5, what="the file to be saved")
    check_eq(vm.out('cat /root/typed.txt').rstrip('\n'), 'first line\nsecond line', "saved text")
    _close(vm, w)


def test_editor_open_edit_save_with_menu(vm):
    vm.out('echo original > /root/edit.txt')
    w = vm.launch('editor /root/edit.txt', 'edit.txt')
    check(vm.wait_text('original', w), "the file's text is not shown")
    vm.click(*vm.wait_text('original', w).center)
    vm.key('ctrl', 'a')
    vm.type('replaced')
    # the menu, not the key: its title stands in the top bar
    at = re.search(r'^menu at=(\d+),(\d+) title=File$', vm.out('wininfo'), re.M)
    check(at, "no File menu in the top bar")
    vm.click(int(at.group(1)), int(at.group(2)))
    vm.click_text('Save', exact=True)
    wait_for(lambda: vm.out('cat /root/edit.txt').strip() == 'replaced', 5, what="the saved file to hold the new text")
    _close(vm, w)


def test_editor_asks_before_losing_changes(vm):
    vm.out('echo keep > /root/ask.txt')
    w = vm.launch('editor /root/ask.txt', 'ask.txt')
    vm.click(*vm.wait_text('keep', w).center)
    vm.type('zzz')
    vm.click(*vm.window(pid=w.pid).close)
    check(vm.wait_text('Save changes to ', w, exact=False), "closing with unsaved changes did not ask")
    vm.click_text('Cancel', w)
    check(vm.window(pid=w.pid) is not None, "Cancel closed the window")
    vm.click(*vm.window(pid=w.pid).close)
    vm.wait_text('Save changes to ', w, exact=False)
    vm.click_text('Discard', w)
    vm.wait_no_window(pid=w.pid)
    check_eq(vm.out('cat /root/ask.txt'), 'keep\n', "Discard must not write the file")


def test_task_manager_lists_and_ends_tasks(vm):
    vm.sh('burn 120 &')
    w = vm.launch('taskmgr', 'Task Manager')
    check(vm.wait_text('burn', w), "the burn task is not listed")
    vm.key('a')                                 # a sleeping system task is listed only with "All" (docs/apps/taskmgr.md)
    check(vm.wait_text('gui', w), "the display server is not listed with all tasks shown")
    vm.click_text('burn', w)
    vm.click_text('End task', w)
    check(vm.wait_text('End task?', w), "no confirmation before ending a task")
    vm.click_text('End task', _dialog(vm, w))
    wait_for(lambda: 'burn' not in vm.tasks().values(), 6, what="burn to be ended")
    for label in ('CPU Usage', 'Memory', 'PID', 'Name'):               # one screen: meters and the task table
        check(vm.wait_text(label, w), "Task Manager does not show %r" % label)
    _close(vm, w)


def test_settings_opens_every_pane(vm):
    w = vm.launch('prefs', 'System Settings')
    vm.wait_text('Search settings', w, timeout=20)
    # eleven pages, none with its name as a title: some have a text that tells that they are open
    marks = {'Appearance': 'Accent colour', 'Date & Time': 'Set date and time', 'Users': 'Add user',
             'About': 'Copy details', 'General': 'Computer name',
             'Services': 'System services'}
    side = vm.wait_text('Search settings', w)
    for page in ('Appearance', 'Network', 'Wi-Fi', 'Mouse', 'Notifications', 'Date & Time', 'Privacy', 'Services', 'Users',
                 'Storage',
                 'Updates', 'About', 'General'):
        # the list of pages may be taller than the window: wheel it to the page, down or back up
        for lines in (-5, 10):
            if vm.find_text(page, w) is not None:
                break
            vm.scroll(side.center[0], side.center[1] + 200, lines)
            time.sleep(0.3)
        vm.click_text(page, w, nth=0)
        if page in marks:
            vm.wait_text(marks[page], w)
        check(vm.window(pid=w.pid) is not None, "System Settings died on the %s page" % page)
    _close(vm, w)


test_settings_opens_every_pane.timeout = 90


def test_settings_scrolls_its_sidebar_and_page(vm):
    w = vm.launch('prefs about', 'System Settings')
    vm.wait_text('Search settings', w, timeout=20)
    # the smallest window: the bottom right corner dragged far up and left
    vm.drag(w.x + w.w + 2, w.y + w.top + w.h + 2, w.x + w.w - 500, w.y + w.top + w.h - 500)
    w = wait_for(lambda: (lambda n: n if (n.w, n.h) == (560, 320) else None)(vm.window(pid=w.pid)), 5,
                 what="System Settings at its smallest")
    bottom = w.y + w.top + w.h

    def seen(label, nth=0):
        t = vm.find_text(label, w, nth=nth)
        return t if t is not None and t.y + t.h <= bottom else None

    side = vm.wait_text('Search settings', w)
    check(seen('Storage') is None, "the whole list of pages fits a window this low")
    vm.scroll(side.center[0], side.center[1] + 150, -10)
    wait_for(lambda: seen('Storage'), 5, what="the end of the list of pages after the wheel")
    check_eq(vm.find_text('Search settings', w).y, side.y, "the search field moved with the list")
    vm.screendump('settings_sidebar_scrolled')

    vm.wait_text('Computer', w)                     # the About page, under its title
    check(seen('Copy details') is None, "the About page fits a window this low")
    vm.scroll(side.x + 300, side.center[1] + 150, -10)
    wait_for(lambda: seen('Copy details'), 5, what="the end of the About page after the wheel")
    vm.screendump('settings_page_scrolled')
    _close(vm, w)


test_settings_scrolls_its_sidebar_and_page.timeout = 60


def test_window_menu(vm):
    vm.need_hooks()
    w = vm.launch('gtest menu', 'Menu')             # the test window with window menus; no app has any
    vm.click_text('Item', exact=True)               # the strip under the title bar belongs to the display server
    check_eq(vm.wininfo()[1]['popup'], POPUP_WINDOW_MENU, "popup after a click on the Item menu")
    vm.click_text('Open', exact=True)
    vm.click_text('View', exact=True)               # a menu with items that can be checked
    check_eq(vm.wininfo()[1]['popup'], POPUP_WINDOW_MENU, "popup after a click on the View menu")
    check(vm.wait_text('Hidden files'), "the View menu does not list its items")
    vm.screendump('window_menu_checks')
    vm.click_text('Details', exact=True)
    _close(vm, w)


def test_apps_give_their_memory_back(vm):
    vm.out('true')

    # FsCache is SenFS's own cache: it grows 64 KB at a time as files are used and is kept, so it is not a leak
    def used():
        m = vm.meminfo()
        return m['MemUsed'] - m['FsCache']

    base = used()
    for cmd in ('counter', 'hellogui', 'explorer', 'editor', 'taskmgr', 'prefs'):
        w = vm.launch(cmd)
        vm.close_window(w)
        wait_for(lambda: vm.ended(w.pid), 5, what="%s to end" % cmd)
    wait_for(lambda: used() - base < 64, 5, what="the heap to return to its level before the apps (%d kB)" % base)


def test_masked_secret_editor_draws_only_asterisks(vm):
    """uigallery page 4: what a masked text area draws, and so what uidump sees, is asterisks."""
    try:
        w = vm.launch('uigallery 4', None)
    except TestFailure:
        raise Skip('uigallery is in the image only when built with UI_GALLERY=1')
    check(vm.wait_text('Show', w), "page 4 did not open")
    vm.click(w.x + w.w // 2, w.y + w.top + 80)
    vm.type('hunter2')
    vm.key('ret')
    vm.type('open sesame')
    check(vm.wait_text('*******', w), "the first line is not seven asterisks")
    check(vm.wait_text('***********', w), "the second line is not eleven asterisks")
    drawn = ' '.join(t.s for t in vm.texts() if t.pid == w.pid)
    check('hunter' not in drawn and 'sesame' not in drawn, "the secret was drawn: %r" % drawn)
    vm.key('ctrl', 'a')
    vm.click_text('Show', w)
    check(vm.wait_text('hunter2', w), "Show does not show the text")
    vm.sh('kill %d' % w.pid)
    vm.wait_no_window(pid=w.pid)


def test_editor_find_and_replace(vm):
    vm.sh('printf "one two\\none Two\\nthree\\n" > /root/find.txt')
    w = vm.launch('editor /root/find.txt', 'find.txt')
    vm.wait_text('three', w)
    vm.key('ctrl', 'f')
    vm.type('two')
    vm.key('ret')
    check(vm.wait_text('1 of 2', w), "the matches are not counted")
    vm.key('f3')
    check(vm.wait_text('2 of 2', w), "F3 did not go to the next match")
    vm.key('f3')
    check(vm.wait_text('1 of 2', w), "the search did not go round")
    vm.key('esc')
    wait_for(lambda: vm.find_text('1 of 2', w) is None, 5, what="Esc to close the bar")
    vm.key('ctrl', 'h')
    vm.click_text('two', w)                          # the search field holds the selected match
    vm.key('tab')                                    # to the Replace field
    vm.key('shift', 'tab')                           # back to the search field, and there again
    vm.key('tab')
    vm.type('2')
    vm.click_text('All', w)
    vm.key('esc')
    vm.key('ctrl', 's')
    wait_for(lambda: vm.out('cat /root/find.txt') == 'one 2\none 2\nthree\n', 5,
             what="every match replaced by what was typed after Tab")
    vm.key('ctrl', 'z')                              # one step
    vm.key('ctrl', 's')
    wait_for(lambda: vm.out('cat /root/find.txt') == 'one two\none Two\nthree\n', 5, what="undo of the whole replacement")
    vm.key('ctrl', 'g')
    vm.type('3\n')
    check(vm.wait_text('Ln 3, Col 1', w), "Go to line did not move the caret")
    vm.type('x')                                     # the keys are the text's again
    check(vm.wait_text('Ln 3, Col 2', w), "typing after Go to line did not reach the text")
    vm.key('ctrl', 'z')
    vm.key('ctrl', 's')                              # nothing to ask about at the close
    _close(vm, w)


def _editor_on(vm, path, content):
    vm.sh('printf "%s" > %s' % (content.replace('\n', '\\n'), path))
    w = vm.launch('editor %s' % path, path.rsplit('/', 1)[1])
    return w


def _saved(vm, path, want, what):
    vm.key('ctrl', 's')
    wait_for(lambda: vm.out('cat %s' % path) == want, 5, what=what)


def _click_holding(vm, qcodes, x, y):
    """A click with keys held, e.g. Alt+click."""
    def keys(down):
        vm.qmp_cmd('input-send-event', events=[
            {'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': k}}} for k in qcodes])
        time.sleep(0.05)
    keys(True)
    vm.click(x, y)
    keys(False)


def test_editor_several_carets(vm):
    w = _editor_on(vm, '/root/carets.txt', 'cat\ncat\ncat\n')
    first = vm.wait_text('cat', w)
    vm.click(first.x, first.center[1])
    vm.key('ctrl', 'alt', 'down')
    vm.key('ctrl', 'alt', 'down')
    check(vm.wait_text('3 selections', w), "Ctrl+Alt+Down twice did not leave three carets")
    vm.type('x')
    _saved(vm, '/root/carets.txt', 'xcat\nxcat\nxcat\n', "a character typed at three carets")
    vm.key('ctrl', 'z')
    _saved(vm, '/root/carets.txt', 'cat\ncat\ncat\n', "one undo for all carets")
    vm.key('esc')
    time.sleep(.6)                                  # the next press is not part of a double click
    vm.click_text('cat', w, double=True)
    vm.key('ctrl', 'd')
    vm.key('ctrl', 'd')
    check(vm.wait_text('3 selections', w), "Ctrl+D did not select the next matches")
    vm.type('dog')
    _saved(vm, '/root/carets.txt', 'dog\ndog\ndog\n', "typing over every match")
    _close(vm, w)


def test_editor_mouse_actions(vm):
    path = '/root/mouse.txt'
    w = _editor_on(vm, path, 'alpha beta\ngamma\ndelta\n')
    gamma = vm.wait_text('gamma', w)
    delta = vm.wait_text('delta', w)
    vm.click(gamma.x, gamma.center[1])
    _click_holding(vm, ('alt',), delta.x, delta.center[1])
    check(vm.wait_text('2 selections', w), "Alt+click did not add a caret")
    vm.type('-')
    _saved(vm, path, 'alpha beta\n-gamma\n-delta\n', "a character typed at both carets")
    vm.key('esc')
    time.sleep(.6)
    alpha = vm.wait_text('alpha beta', w)
    vm.click(alpha.x + 3, alpha.center[1], double=True)
    vm.click(alpha.x + 3, alpha.center[1])          # the third press takes the line
    vm.key('delete')
    _saved(vm, path, '-gamma\n-delta\n', "a triple click to select the whole line")
    time.sleep(.6)
    g = vm.wait_text('-gamma', w)
    d = vm.wait_text('-delta', w)
    vm.click(g.x + g.w - 3, g.center[1], double=True)       # the word gamma
    time.sleep(.6)
    vm.drag(g.x + g.w - 8, g.center[1], d.x + d.w + 20, d.center[1])
    _saved(vm, path, '-\n-deltagamma\n', "the selected word to move where it was dragged")
    _close(vm, w)


def test_editor_print(vm):
    vm.sh('printf "first line\\nsecond line\\n" > /root/print.txt; printf "other\\n" > /root/later.txt', ok=True)
    w = vm.launch('editor /root/print.txt', 'print.txt')
    vm.wait_text('second line', w)
    vm.key('ctrl', 'p')
    vm.wait_window('Print', timeout=30)
    vm.sh('winlaunch "editor /root/later.txt"', ok=True)    # handed to this Editor while the dialog is up: it waits
    time.sleep(2)
    vm.key('esc')
    vm.wait_no_window('Print')
    check(vm.wait_window('later.txt'), "the file opened meanwhile did not arrive as a tab")
    w = vm.window('later.txt')
    vm.type('x')
    vm.key('ctrl', 'p')
    vm.wait_window('Print', timeout=30)
    # the dialog covers the Editor's close button: out of the way by its title bar first
    d = vm.window('Print')
    vm.drag(d.x + d.w // 2, d.y + d.top // 2, d.x + d.w // 2, d.y + d.top // 2 + 130)
    vm.click(*vm.window(pid=w.pid, title='later.txt *').close)      # the Editor's own close button
    vm.wait_no_window('Print')
    check(vm.wait_text('Save changes to later.txt?', None), "unsaved text was not asked about")
    vm.click_text('Discard')
    wait_for(lambda: vm.ended(w.pid), 5, what="the app's task to end")


def test_editor_keeps_a_file_that_is_not_utf8(vm):
    vm.sh('echo //4gaGVhZApib2R5Cg== | base64 -d > /root/raw.bin', ok=True)
    w = vm.launch('editor /root/raw.bin', 'raw.bin')
    check(vm.wait_text('read only', w, exact=False), "the status bar does not say that the file is read only")
    body = vm.wait_text('body', w)
    vm.click(body.x, body.center[1])
    vm.type('zzz')
    vm.key('delete')
    vm.key('ctrl', 'shift', 'k')
    check(vm.wait_text('body', w), "a read only text was changed")
    check(vm.window('raw.bin *') is None, "a read only text shows as changed")
    vm.key('ctrl', 's')                              # asks for another name
    vm.wait_window('Save', timeout=30)
    time.sleep(.5)                                  # the chooser takes no input for its first 300 ms
    vm.click_text('Cancel')
    vm.wait_no_window('Save')
    check(vm.out('base64 /root/raw.bin').strip() == '//4gaGVhZApib2R5Cg==', "the file on disk changed")
    _close(vm, w)


def test_editor_language_list_waits_for_a_choice(vm):
    vm.sh('echo words > /root/plain.txt', ok=True)
    w = vm.launch('editor /root/plain.txt', 'plain.txt')
    vm.click_text('Plain text', w)                  # the language in the status bar
    check(vm.wait_text('Get languages...'), "the list of languages did not open")
    time.sleep(1)
    check(vm.window('Software') is None, "the click that opened the list also chose from it")
    vm.key('esc')
    vm.click_text('View', exact=True)               # the same list from the menu
    vm.click_text('Language...')
    check(vm.wait_text('Get languages...'), "View > Language did not open the list")
    vm.key('esc')
    _close(vm, w)


def test_editor_finds_a_letter_that_stands_millions_of_times(vm):
    vm.sh('printf "%s\\n" ' + 'a' * 63 + ' > /root/many.txt', ok=True)
    for _ in range(16):                             # 4 MB
        vm.sh('cat /root/many.txt /root/many.txt > /root/many.t; mv /root/many.t /root/many.txt', timeout=60, ok=True)
    w = vm.launch('editor /root/many.txt', 'many.txt', timeout=60)
    vm.key('ctrl', 'f')
    vm.type('a')
    vm.key('ret')
    check(vm.wait_text('1 of 9999', w, timeout=60), "the matches are not counted")
    check(not vm.ended(w.pid), "the Editor ended")
    _close(vm, w)
    vm.sh('rm /root/many.txt', ok=True)


test_editor_finds_a_letter_that_stands_millions_of_times.timeout = 240
