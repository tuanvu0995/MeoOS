"""Logging out, restarting and shutting down ask the apps first (docs/ui/lifecycle.md): an app with unsaved work
is waited for, the panel offers "Cancel" and "... anyway", a hung app cannot block, and a shutdown from the
console waits only a bounded time."""
import glob
import os
import subprocess
import sys
import time
sys.path.append("tools")
import hostsdk  # noqa: F401  (SDKROOT on macOS)
from c3test import *

BOOT = False            # each test boots the machine itself: most of them end it
DOC = '/root/unsaved.txt'


def _boot(vm, fresh=True):
    vm.boot(fresh_disk=fresh, timeout=90)
    vm.sign_in()            # again: on a slow host the console's login can come before the display server


def _editor(vm, text):
    """Editor with `text` typed and not saved."""
    vm.sh('echo start > %s' % DOC)
    w = vm.launch('editor %s' % DOC, 'unsaved.txt')
    vm.type(text)
    vm.wait_text('unsaved.txt *', exact=False, timeout=20)
    return w


def _answer(vm, owner, label, ends_the_machine=False):
    """Press a button of the question that window `owner` asks: a window of its own, over it."""
    d = wait_for(lambda: next((x for x in vm.windows() if x.pid == owner.pid and x.id != owner.id), None), 10,
                 what="the question's window")
    time.sleep(0.5)                                 # a dialog takes no press for a moment after it opens
    def button():
        return next((t for t in vm.texts()           # inside the question: the panel has a "Cancel" too
                     if t.s == label and d.x <= t.x < d.x + d.w and d.y <= t.y < d.y + d.top + d.h), None)
    vm.click(*wait_for(button, 6, what="%r in the question" % label).center)
    if not ends_the_machine:                        # a machine that goes down cannot be asked for its windows
        wait_for(lambda: not any(x.id == d.id for x in vm.windows()), 6, what="the question to close")


def _window(vm, w):
    """The window w as it is now: its question is another window of the same app."""
    return next((x for x in vm.windows() if x.id == w.id), None)


def _choose(vm, item):
    """An item of the power menu."""
    vm.open_power_menu()
    vm.click(*vm.wait_text(item).center)


def _panel_text(vm, label, timeout=8.0):
    """The lowest text equal to label: the panel is at the bottom of the screen, app dialogs are above it."""
    def find():
        found = [t for t in vm.texts() if t.s == label]
        return max(found, key=lambda t: t.y) if found else None
    text = wait_for(find, timeout, what="%r in the panel" % label)
    time.sleep(0.6)                                 # the panel takes no press in its first half second
    return text


def _state(vm):
    return vm.out('session').strip()        # "session: <state>"


def _set_password(vm, user, password):
    """For the lock screen: an account without a password cannot unlock it."""
    m = vm.mark()
    vm.send('passwd %s\r' % user)
    for prompt in ('New password: ', 'Retype new password: '):
        vm.expect(prompt, 40, mark=m, what="passwd's prompt")
        m = vm.mark()
        vm.send(password + '\r')
    vm.expect(r'updated successfully', 40, mark=m)


def _no_panel(vm):
    check(not any(t.s == '1 app is still open' for t in vm.texts()), "the panel is still on screen")


def test_shut_down_waits_and_cancel_keeps_the_text(vm):
    _boot(vm)
    w = _editor(vm, 'kept')
    _choose(vm, 'Shut down')
    vm.wait_text('Save changes to unsaved.txt?')
    _panel_text(vm, '1 app is still open')
    check(vm.find_text('"unsaved.txt" has unsaved changes') is not None, "the panel does not show what holds it")
    check(vm.find_text('Editor', exact=True) is not None, "the panel does not name the app")
    vm.screendump('panel-shutdown-light')
    vm.out('settings set ui.dark 1')
    time.sleep(1.0)
    vm.screendump('panel-shutdown-dark')
    vm.out('settings set ui.dark 0')
    time.sleep(6)                                   # nothing happens on its own
    check(vm.alive(), "the machine went down without being told to")
    vm.click(*_panel_text(vm, 'Cancel').center)
    wait_for(lambda: not any(t.s == '1 app is still open' for t in vm.texts()), 5, what="the panel to go")
    _answer(vm, w, 'Cancel')                        # the app's own question
    check(vm.window(pid=w.pid) is not None, "the editor was closed")
    vm.key('ctrl', 's')
    wait_for(lambda: 'kept' in vm.out('cat %s' % DOC), 5, what="the typed text to be saved")


test_shut_down_waits_and_cancel_keeps_the_text.timeout = 150


def test_saving_lets_the_shutdown_go_on(vm):
    _boot(vm)
    w = _editor(vm, 'saved')
    m = vm.mark()
    _choose(vm, 'Shut down')
    _panel_text(vm, 'Shut down anyway')
    _answer(vm, w, 'Save', ends_the_machine=True)
    vm.wait_off(30)
    check_in('[power] shutting down', vm.since(m), "console output")
    _boot(vm, fresh=False)
    check_in('saved', vm.out('cat %s' % DOC), "the file after the shutdown")


test_saving_lets_the_shutdown_go_on.timeout = 180


def test_restart_anyway_with_a_hung_app(vm):
    _boot(vm)
    vm.launch('guihang', 'Hung')
    m = vm.mark()
    _choose(vm, 'Restart')
    t = _panel_text(vm, 'Restart anyway')
    check(vm.find_text('guihang') is not None, "the panel does not name the hung app")
    vm.click(*t.center)
    vm.expect(r'meoos login: ', 40, mark=m, what="the login prompt after Restart anyway")


test_restart_anyway_with_a_hung_app.timeout = 150


def test_apps_that_close_do_not_bring_up_the_panel(vm):
    _boot(vm)
    vm.launch('counter', 'Counter')
    m = vm.mark()
    _choose(vm, 'Shut down')
    vm.wait_off(20)
    check_in('[power] shutting down', vm.since(m), "console output")


test_apps_that_close_do_not_bring_up_the_panel.timeout = 120


def test_log_out_asks_and_anyway_logs_out(vm):
    _boot(vm)
    w = _editor(vm, 'lost')
    vm.key('ctrl', 'alt', 'backspace')
    t = _panel_text(vm, 'Log out anyway')
    check_in('active', _state(vm), "the session while the panel is up")
    vm.click(*t.center)
    wait_for(lambda: _state(vm).startswith('none'), 15, what="the log out")
    wait_for(lambda: w.pid not in vm.tasks(), 8, what="the editor to end")
    check_eq(vm.out('cat %s' % DOC), 'start\n', "the file: nothing was saved on the user's behalf")


test_log_out_asks_and_anyway_logs_out.timeout = 120


def test_locking_drops_the_request(vm):
    _boot(vm)
    _set_password(vm, vm.desktop_user, 'unlock-me')
    _editor(vm, 'still')
    vm.key('ctrl', 'alt', 'backspace')
    _panel_text(vm, 'Log out anyway')
    vm.out('session lock')
    time.sleep(1.0)
    check_in('locked', _state(vm), "the session after locking")
    vm.type('unlock-me')
    vm.key('ret')
    wait_for(lambda: _state(vm).startswith('active'), 10, what="the unlock")
    _no_panel(vm)


test_locking_drops_the_request.timeout = 120


def test_settings_restart_asks_and_cancel_keeps_the_text(vm):
    _boot(vm)
    w = _editor(vm, 'mine')
    settings = vm.launch('prefs general', 'Settings')
    vm.click_text('Restart', settings)
    _panel_text(vm, 'Restart anyway')
    time.sleep(6)                                   # no bounded wait here: a person is asked
    vm.click(*_panel_text(vm, 'Cancel').center)
    _answer(vm, w, 'Cancel')                        # the editor's own question
    vm.key('ctrl', 's')
    wait_for(lambda: 'mine' in vm.out('cat %s' % DOC), 5, what="the typed text to be saved")


test_settings_restart_asks_and_cancel_keeps_the_text.timeout = 120


def test_a_resize_edge_under_the_panel_does_not_take_the_click(vm):
    _boot(vm)
    w = _editor(vm, 'edge')
    vm.key('ctrl', 'alt', 'backspace')
    _panel_text(vm, '1 app is still open')          # the panel is up: the editor's own "Cancel" is another one
    _answer(vm, w, 'Cancel')                        # the editor stays open and can be dragged
    cancel = _panel_text(vm, 'Cancel').center
    w = _window(vm, w)
    # move the editor so that its left edge runs under "Cancel", by a point of the title bar near that edge
    gx, gy = w.x + 120, w.grip[1]
    vm.drag(gx, gy, gx + cancel[0] - 1 - w.x, gy + cancel[1] - 300 - w.y)
    w = _window(vm, w)
    check(-6 <= cancel[0] - w.x < 3 and w.y < cancel[1] < w.y + w.top + w.h,
          "the editor's edge is not under the button: %r, button at %r" % (w, cancel))
    vm.click(*cancel)
    wait_for(lambda: not any(t.s == '1 app is still open' for t in vm.texts()), 5, what="the panel to go")
    check_eq((_window(vm, w).h, _window(vm, w).w), (w.h, w.w), "the window's size")


test_a_resize_edge_under_the_panel_does_not_take_the_click.timeout = 120


def test_a_second_choice_takes_the_place_of_the_first(vm):
    _boot(vm)
    _editor(vm, 'twice')
    vm.key('ctrl', 'alt', 'backspace')
    _panel_text(vm, 'Log out anyway')
    _choose(vm, 'Shut down')
    t = _panel_text(vm, 'Shut down anyway')
    check(not any(x.s == 'Log out anyway' for x in vm.texts()), "both requests are shown")
    time.sleep(0.6)                                 # the panel arms anew when its label changes
    m = vm.mark()
    vm.click(*t.center)
    vm.wait_off(30)
    check_in('[power] shutting down', vm.since(m), "console output")


test_a_second_choice_takes_the_place_of_the_first.timeout = 120


def _image_tool(vm):
    """The host tool that copies files into the disk image (senfs/docs/senfs-tool.md), built here."""
    tool = os.path.join(vm.outdir, 'senfs')
    sources = glob.glob('senfs/src/*.c') + glob.glob('senfs/tool/*.c')
    r = subprocess.run(['cc', '-std=c11', '-O2', '-Isenfs/include', '-Isenfs/src', '-o', tool] + sources,
                       capture_output=True, text=True)
    check(r.returncode == 0, "the senfs tool does not build: %s" % r.stderr[-500:])
    return tool


def test_a_program_file_named_like_an_app_is_not_taken_for_it(vm):
    """The panel names a window by the app id the loader gave its program, not by the name of its file."""
    tool = _image_tool(vm)
    _boot(vm)                                       # formats the disk
    vm.send('poweroff\r')
    vm.wait_off(30)
    program = os.path.join(os.path.dirname(vm.kernel), 'sysimg', 'editor.elf')
    r = subprocess.run([tool, 'put', vm.disk, program, '/root/editor', '--parents', '--mode', '755'],
                       capture_output=True, text=True)
    check(r.returncode == 0, "could not put the program into the image: %s" % r.stderr)
    _boot(vm, fresh=False)
    vm.launch('/root/editor', 'Editor', timeout=30)     # its own title: an app chooses that
    vm.type('loose')
    vm.key('ctrl', 'alt', 'backspace')
    head = _panel_text(vm, '1 app is still open', timeout=20)
    names = [t.s for t in vm.texts() if t.y > head.y]       # the panel's rows, not the program's own windows
    check('app:editor' in names, "the loose program is not marked as one: %s" % names)
    check('Editor' not in names, "a loose program passes for Editor")


test_a_program_file_named_like_an_app_is_not_taken_for_it.timeout = 240


def test_a_new_file_can_be_saved_while_shutting_down(vm):
    """The file chooser stays up and answerable: it gets no close request and the panel steps aside for it. Also
    while its window exists and is not yet marked as standing over the editor, which "guestgap" draws out."""
    _boot(vm)
    vm.out('guestgap 3000')
    w = vm.launch('editor', 'Editor')
    vm.type('fresh')
    _choose(vm, 'Shut down')
    _panel_text(vm, '1 app is still open')
    _answer(vm, w, 'Save')                          # no name yet: the file chooser opens
    chooser = wait_for(lambda: next((x for x in vm.windows() if x.pid != w.pid), None), 15, what="the file chooser")
    time.sleep(5)                                   # past the gap, and past the panel's delay
    check(_window(vm, chooser) is not None, "the chooser was closed")
    check(not any(t.s == '1 app is still open' for t in vm.texts()), "the panel is over the chooser")
    m = vm.mark()
    def button():
        return next((t for t in vm.texts() if t.s == 'Save' and t.pid == chooser.pid), None)
    vm.click(*wait_for(button, 10, what="the chooser's Save").center)
    vm.wait_off(30)
    check_in('[power] shutting down', vm.since(m), "console output")
    _boot(vm, fresh=False)
    found = vm.out('find / -name untitled.txt')
    check('untitled.txt' in found, "the new file is not on disk")
    check_in('fresh', vm.out('cat %s' % found.split()[0]), "the saved text")


test_a_new_file_can_be_saved_while_shutting_down.timeout = 240


def test_console_poweroff_waits_a_bounded_time(vm):
    _boot(vm)
    vm.launch('guihang', 'Hung')
    _editor(vm, 'gone')
    m = vm.mark()
    start = time.time()
    vm.send('poweroff\r')
    vm.wait_off(30)
    took = time.time() - start
    vm.note('poweroff with a hung app and an unsaved editor: %.1f s' % took)
    check(4 <= took <= 15, "the shutdown took %.1f s: it should wait about 5 s for the apps" % took)
    check_in('[power] shutting down', vm.since(m), "console output")


test_console_poweroff_waits_a_bounded_time.timeout = 120
