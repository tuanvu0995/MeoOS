"""The title the shell gives its terminal: the current directory (OSC 2).

It is read with `ptytest title`, a test program of a TESTS=1 image; without it only the serial console is checked."""
from c3test import *


def test_the_serial_console_gets_no_title(vm):
    mark = vm.mark()
    vm.out('cd /tmp')
    vm.out('cd')
    check('\x1b]' not in vm.since(mark), "a title on the serial console: %r" % vm.since(mark))


def _titles(vm, line):
    status, out = vm.sh("ptytest title '%s'" % line, timeout=30)
    if status != 0:
        raise Skip("needs ptytest, part of a TESTS=1 image")
    return [l[len('title: '):] for l in out.split('\n') if l.startswith('title: ')]


def test_the_title_follows_the_directory(vm):
    check_eq(_titles(vm, 'cd /tmp'), ['~', '/tmp'], "at login and after cd")
    vm.out('mkdir -p /root/sub')
    check_eq(_titles(vm, 'cd sub')[-1], '~/sub', "below home")


def test_a_name_cannot_break_the_sequence(vm):
    vm.out('mkdir /tmp/$(echo -e "a\\007\\033]2;evil")')
    check_eq(_titles(vm, 'cd /tmp/a*')[-1], '/tmp/a]2;evil', "control characters are left out")


def test_a_long_path_is_cut_on_a_character(vm):
    name = 'é' * 29                             # 58 bytes; with its parents more than the title holds
    vm.out('mkdir -p /tmp/long-directory-name/%s' % name)
    title = _titles(vm, 'cd /tmp/long-directory-name/%s' % name)[-1]
    check(title.startswith('...') and title.endswith(name), "the end of the path is kept: %r" % title)
    check(len(title.encode()) <= 64 + 3 and '\ufffd' not in title, "bounded, whole characters: %r" % title)
