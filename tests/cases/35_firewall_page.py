"""The Firewall page of System Settings: it shows the open ports, a rule added there is saved only after an
administrator agreed, and Revert drops it. "Add rule" is a window of its own. A new rule may name only a service
or an installed app, here and in the "firewall" command. Saves the page and the dialogs (C3_KEEP=1 keeps the
pictures).
"""
import time
from c3test import *

BOOT = False
USER, PASSWORD = 'tester', 'secret12'


def _page(vm):
    return vm.wait_window('System Settings', timeout=20)


def _rules(vm):
    return vm.out('firewall status')


def _settings_windows(vm):
    return [w for w in vm.wininfo()[0] if w.title == 'System Settings']


def _open_dialog(vm):
    vm.click_text('Add...', _page(vm))
    vm.wait_text('Add rule')
    wait_for(lambda: len(_settings_windows(vm)) == 2, 5, what="the dialog's own window")
    time.sleep(0.6)                                 # a new window takes no input at once


def _closed(vm):
    wait_for(lambda: len(_settings_windows(vm)) == 1, 5, what="the dialog to close")


def _add_rule(vm, port):
    """Type the port into the field that has the focus and press Enter."""
    _open_dialog(vm)
    vm.type(port)
    vm.key('ret')


def test_open_the_page(vm):
    vm.extra_args = list(vm.arch.NET_ARGS)
    vm.boot(fresh_disk=True, timeout=90)
    vm.need_hooks()
    vm.sh('id %s >/dev/null 2>&1 || useradd %s' % (USER, USER), ok=True)
    m = vm.mark()
    vm.send('passwd %s\r' % USER)
    vm.expect(r'New password: ', 10, mark=m)
    vm.send(PASSWORD + '\r')
    vm.expect(r'Retype new password: ', 10, mark=m)
    vm.send(PASSWORD + '\r')
    vm.expect(r'password updated successfully', 40, mark=m)
    vm.out('admin add %s' % USER)
    check_eq(vm.desktop_user, USER, "the account at the screen")
    vm.out('service enable httpd; service start httpd')
    m = vm.mark()
    vm.send('su %s\r' % USER)
    vm.expect(r'\$ ', 10, mark=m)
    vm.sh('prefs firewall &')
    m = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=m)
    _page(vm)
    for text in ('Rules', 'No rules', 'Open ports', 'Web server', 'Local network', 'Blocked packets'):
        vm.wait_text(text, _page(vm))


test_open_the_page.timeout = 180


def test_the_command_refuses_unknown_names(vm):
    for name in ('2o0', 'no-such-app'):
        status, out = vm.sh('firewall allow from lan to %s' % name)
        check(status != 0 and 'Unknown service %s' % name in out, "%s was taken: %r" % (name, out))
    for name in ('sharing', 'notes'):               # a service, and an installed app
        vm.out('firewall allow from lan to %s' % name)
        vm.out('firewall delete 1')
    # a rule that is in the file stays valid without its app
    vm.out("echo 'deny from any to gone-app' > /etc/firewall.conf")
    vm.out('firewall reload')
    check_in('deny from any to gone-app', _rules(vm), "a stored rule of a removed app")
    vm.out('firewall delete 1')


def test_the_dialog(vm):
    for wrong in ('2O0', 'no-such-app'):
        _add_rule(vm, wrong)
        vm.wait_text('Unknown service')
        vm.key('esc')
        _closed(vm)
    # From is a drop-down; with Address its field takes the focus
    _open_dialog(vm)
    vm.click_text('Port or service', dx=200, dy=-28)       # the control of the row above
    vm.click_text('Address')
    time.sleep(0.3)
    vm.screendump('firewall-dialog-address')
    vm.type('192.0.2.300')
    vm.key('ret')
    vm.wait_text('Invalid address')
    time.sleep(0.3)
    vm.screendump('firewall-dialog-error')
    for _ in range(3):
        vm.key('backspace')
    vm.type('7')
    vm.click_text('Port or service', dx=200)
    vm.type('notes')
    vm.key('ret')
    _closed(vm)
    vm.wait_text('192.0.2.7', _page(vm))
    vm.wait_text('notes', _page(vm))
    vm.click_text('Revert', _page(vm))
    vm.wait_text('No rules', _page(vm))


def test_revert_and_apply(vm):
    _add_rule(vm, '8080')
    vm.wait_text('8080', _page(vm))
    check('8080' not in _rules(vm), "a rule was saved without Apply")
    vm.click_text('Revert', _page(vm))
    vm.wait_text('No rules', _page(vm))
    _add_rule(vm, '8080')
    vm.click_text('Apply', _page(vm))
    vm.wait_text('Change firewall rules?', timeout=10)
    vm.type(PASSWORD)
    vm.key('ret')
    wait_for(lambda: 'allow from lan to 8080/tcp' in _rules(vm), 20, step=1, what="the saved rule")


test_revert_and_apply.timeout = 150


def test_pictures(vm):
    vm.screendump('firewall-light')
    vm.out('settings set ui.dark 1')
    time.sleep(1.5)
    vm.screendump('firewall-dark')
    _open_dialog(vm)
    vm.screendump('firewall-dialog-add-dark')
    vm.type('8000')
    vm.key('ret')
    _closed(vm)
    vm.click_text('Apply', _page(vm))
    vm.wait_text('Change firewall rules?', timeout=10)
    time.sleep(0.8)
    vm.screendump('firewall-dialog-password-dark')
    vm.key('esc')
    wait_for(lambda: not vm.find_text('Change firewall rules?'), 5, what="the question to close")


test_pictures.timeout = 60


def test_closing_settings_with_the_dialog_open(vm):
    vm.click_text('Revert', _page(vm))
    _open_dialog(vm)
    page = max(_settings_windows(vm), key=lambda w: w.w)
    vm.click(*page.close)
    wait_for(lambda: not _settings_windows(vm), 8, what="both windows to close")
    check('prefs' not in vm.tasks().values(), "System Settings is still running")


test_closing_settings_with_the_dialog_open.timeout = 60
