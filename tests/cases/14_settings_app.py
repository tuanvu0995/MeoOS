"""System Settings in depth: passwords and users on the Users page, time zone and clock on Date & Time.

Status: run and passing on settings-restyle. On an image with the
earlier System Settings every test is skipped.

The Users page lists ordinary accounts only (uid 1000 and up): root's password is not set there.
The clock is not stored in the machine's hardware clock, so only the time zone is checked over a restart.
"""
import re
from c3test import *

PASSWORD = 'first-secret-1'
OTHER = 'second-secret-2'
REFUSED = 'Name taken or invalid'
ADMIN, ADMIN_PW = 'boss', 'administrator-pw-1'


def _ensure_admin(vm):
    """Where the desktop does not run as root, changing accounts asks for an administrator (docs/ui/login-lock.md)."""
    if vm.desktop_user == 'root' or vm.sh('id %s' % ADMIN)[0] == 0:
        return
    vm.out('useradd %s' % ADMIN)
    m = vm.mark()
    vm.send('passwd %s\r' % ADMIN)
    vm.expect(r'New password: ', 10, mark=m)
    vm.send(ADMIN_PW + '\r')
    vm.expect(r'Retype new password: ', 10, mark=m)
    vm.send(ADMIN_PW + '\r')
    vm.expect(r'updated successfully', 30, mark=m)
    vm.out('admin add %s' % ADMIN)


def _consent(vm, question, instead=None):
    """Answer the administrator dialog, if the system asks one. instead: a text that shows it did not ask."""
    if vm.desktop_user == 'root':
        return
    seen = wait_for(lambda: (vm.find_text(question) and 'asked') or (instead and vm.find_text(instead, exact=False) and 'not'),
                    10, what="the administrator dialog %r" % question)
    if seen == 'asked':
        vm.type(ADMIN)
        vm.key('tab')
        vm.type(ADMIN_PW)
        vm.key('ret')


def is_restyled(vm, w):
    """Wait until the app has drawn its sidebar, then tell which System Settings this is."""
    def sidebar():
        if vm.find_text('Search settings', w):
            return 'new'
        return 'old' if vm.find_text('Users & Groups', w) else None
    return wait_for(sidebar, 20, what="the sidebar of System Settings") == 'new'


def _open(vm, page):
    """System Settings on a page (the start of the page's name is enough)."""
    vm.need_hooks()
    _ensure_admin(vm)
    w = vm.launch('prefs %s' % page, 'System Settings')
    if not is_restyled(vm, w):
        vm.close_window(w)
        raise Skip("needs the restyled System Settings")
    return w


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what="System Settings to end")


def _type_into(vm, x, y, text):
    vm.click(x, y)
    vm.key('ctrl', 'a')
    vm.type(text)


def _open_password_dialog(vm, w, user):
    vm.click_text(user, w)                                      # the row of the table: the topmost such text
    vm.wait_text(user, w, nth=1)                                # and the group below it, named for the account
    vm.click_text('Change...', w, nth=1)                        # the first one changes the picture
    vm.wait_text('Change password for %s' % user, w)


def _fill(vm, *fields):
    """Type into the fields of an open dialog: the first has the keyboard, Tab goes to the next."""
    for i, text in enumerate(fields):
        if i:
            vm.key('tab')
        vm.type(text)


def _change_password(vm, w, user, new, repeat):
    _open_password_dialog(vm, w, user)
    _fill(vm, new, repeat)
    vm.click_text('Change', w)


def _add_user(vm, w, name, password=PASSWORD):
    vm.click_text('Add user', w)
    vm.wait_text('Repeat password', w)
    _fill(vm, name, password, password)
    vm.click_text('Add', w)
    _consent(vm, 'Add user %s?' % name, instead=REFUSED)


def _gone(vm, w, text):
    wait_for(lambda: vm.find_text(text, w) is None, 10, what="%r to close" % text)


def _shadow(vm, user):
    for line in vm.out('cat /etc/shadow').split('\n'):
        if line.startswith(user + ':'):
            return line.split(':', 1)[1]
    return None


def _restart_and_login(vm, user, password):
    m = vm.mark()
    vm.send('reboot\r')
    vm.expect(r'meoos login: ', 60, mark=m, what="the login prompt after reboot")
    vm.login(user, password)


def test_mismatched_passwords_change_nothing(vm):
    w = _open(vm, 'users')
    _add_user(vm, w, 'carol')
    vm.wait_text('carol', w)
    before = _shadow(vm, 'carol')
    _change_password(vm, w, 'carol', PASSWORD, OTHER)
    vm.wait_text('Passwords do not match', w)
    check_eq(_shadow(vm, 'carol'), before, "the password after two different entries")
    vm.key('esc')
    _close(vm, w)


def test_empty_password_is_not_accepted(vm):
    w = _open(vm, 'users')
    _add_user(vm, w, 'dave')
    vm.wait_text('dave', w)
    before = _shadow(vm, 'dave')
    _open_password_dialog(vm, w, 'dave')
    vm.click_text('Change', w)
    vm.wait_text('At least 6 characters', w)
    check_eq(_shadow(vm, 'dave'), before, "the password after an empty entry")
    vm.key('esc')
    _close(vm, w)


def test_add_user(vm):
    w = _open(vm, 'users')
    _add_user(vm, w, 'alice')
    _gone(vm, w, 'Repeat password')
    vm.wait_text('alice', w)
    check_eq(vm.sh('id alice')[0], 0, "the new account")
    check_eq(vm.sh('test -d /home/alice')[0], 0, "the new user's home folder")
    check(_shadow(vm, 'alice').startswith('$p5$'), "the password is not stored as a hash")
    _close(vm, w)


def test_duplicate_and_bad_user_names_are_refused(vm):
    w = _open(vm, 'users')
    _add_user(vm, w, 'alice2')
    _gone(vm, w, 'Repeat password')
    _close(vm, w)
    accounts = vm.out('cat /etc/passwd /etc/shadow /etc/group')
    for name in ('alice2', 'root', '9start', 'Upper', 'has space', 'x' * 70):
        w = _open(vm, 'users')                                   # a new window: no message left from the last name
        _add_user(vm, w, name)
        vm.wait_text(REFUSED, w)
        check_eq(vm.out('cat /etc/passwd /etc/shadow /etc/group'), accounts, "account files after adding %r" % name)
        vm.key('esc')
        _close(vm, w)


test_duplicate_and_bad_user_names_are_refused.timeout = 150


def test_new_user_logs_in_after_restart(vm):
    w = _open(vm, 'users')
    _add_user(vm, w, 'erin')
    _gone(vm, w, 'Repeat password')
    before = _shadow(vm, 'erin')
    _change_password(vm, w, 'erin', OTHER, OTHER)
    _consent(vm, 'Change password for erin?')
    _gone(vm, w, 'Change password for erin')
    check(_shadow(vm, 'erin') != before, "erin's password did not change")
    _close(vm, w)
    _restart_and_login(vm, 'erin', OTHER)
    check_eq(vm.out('whoami').strip(), 'erin', "who is logged in")
    vm.send('exit\r')
    vm.expect(r'meoos login: ', 20, what="the login prompt after logout")
    vm.login('root')


test_new_user_logs_in_after_restart.timeout = 150


def test_root_is_not_on_the_users_page(vm):
    """Root's password is changed by root alone, on the console: the page does not offer the account."""
    w = _open(vm, 'users')
    vm.wait_text('Accounts', w)
    check(vm.find_text('root', w) is None, "root is listed")
    _close(vm, w)


def _clock_text(vm, w, form):
    """What a field of the Clock group shows: the text of the window that has this form."""
    def find():
        for t in vm.texts():
            if t.pid == w.pid and re.fullmatch(form, t.s):
                return t
        return None
    return wait_for(find, 5, what="a field of the form %s" % form)


DATE = r'\d{4}-\d{2}-\d{2}'
TIME = r'\d{2}:\d{2}'


def _set_clock(vm, w, date, clock):
    _type_into(vm, *_clock_text(vm, w, DATE).center, date)
    _type_into(vm, *_clock_text(vm, w, TIME).center, clock)
    vm.click_text('Set date and time', w)


def _now(vm):
    return vm.out('date').strip()


def _known_clock(vm):
    """A machine with no network does not know the time, and the fields are empty then."""
    vm.out('date -s "2029-06-15 12:00:00"')


def test_set_date_and_time(vm):
    _known_clock(vm)
    w = _open(vm, 'date')
    _set_clock(vm, w, '2030-01-02', '03:04')
    wait_for(lambda: '2030' in _now(vm), 5, what="the clock to be set (date says %r)" % _now(vm))
    check(re.search(r'Jan\s+2 03:0\d', _now(vm)), "date after setting it: %r" % _now(vm))
    _close(vm, w)


def test_impossible_date_and_time_are_refused(vm):
    """The page says which field is wrong and the clock stays as it was."""
    for date, clock, says in (('2031-02-30', '10:00', 'Invalid date'), ('2031-13-01', '10:00', 'Invalid date'),
                              ('2031-01-01', '25:00', 'Invalid time'), ('1999-12-31', '10:00', 'Invalid date'),
                              ('2031-1-1', '10:00', 'Invalid date')):
        _known_clock(vm)
        w = _open(vm, 'date')                                    # a new window: fields follow the clock again
        _set_clock(vm, w, date, clock)
        vm.wait_text(says, w)
        check('2029' in _now(vm), "the clock took %s %s: %r" % (date, clock, _now(vm)))
        _close(vm, w)


test_impossible_date_and_time_are_refused.timeout = 150


def test_computer_name(vm):
    """A name that is not allowed is reported and not saved; a good one replaces the file in one step."""
    vm.out('echo meoos > /etc/hostname')
    w = _open(vm, 'general')
    field = vm.wait_text('meoos', w)
    _type_into(vm, *field.center, 'bad name')
    vm.wait_text('Invalid name', w)
    check(' ' not in vm.out('cat /etc/hostname'), "a name with a space was saved")
    _type_into(vm, *field.center, 'good-name')
    wait_for(lambda: vm.out('cat /etc/hostname') == 'good-name\n', 5, what="the new name in /etc/hostname")
    check(vm.sh('test -e /etc/hostname.new')[0] != 0, "the temporary file was left behind")
    _close(vm, w)


def test_time_zone_is_kept_over_a_restart(vm):
    vm.out('settings set time.zone +07:00')                      # an offset from before: the row shows it
    w = _open(vm, 'date')
    vm.wait_text('UTC+7', w, timeout=8)
    vm.click_text('Change...', w)
    vm.wait_text('Time zone', w)
    vm.type('singap')                                            # typing chooses the first match
    vm.wait_text('Singapore', w)
    vm.key('ret')
    wait_for(lambda: vm.out('settings get time.zone').strip() == 'Asia/Singapore', 5, what="the new time zone")
    _close(vm, w)
    _restart_and_login(vm, 'root', PASSWORD if _shadow(vm, 'root') else None)
    check_eq(vm.out('settings get time.zone').strip(), 'Asia/Singapore', "time zone after a restart")
    check_eq(vm.out('settings get time.city').strip(), 'Singapore', "city after a restart")
    check_eq(vm.out('cat /etc/timezone').strip(), 'Asia/Singapore', "/etc/timezone after a restart")


test_time_zone_is_kept_over_a_restart.timeout = 120
