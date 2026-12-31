"""The saved history: $HOME/.sh_history (shell/history.c)."""
import time
from c3test import *

FILE = '/root/.sh_history'


def _line(vm, text, prompt=r'# ', timeout=15):
    """Type exactly this line at a prompt; returns what was written until the next prompt"""
    mark = vm.mark()
    vm.send(text + '\r')
    vm.expect(r'\n.*?' + prompt, timeout, mark=mark, what="the prompt after %r" % text)
    return vm.since(mark).replace('\r', '')


def _saved(vm, path=FILE):
    return vm.out('cat %s' % path).split('\n')


def test_lines_are_saved_for_the_owner_only(vm):
    _line(vm, 'history -c')
    for text in ('echo first', 'echo twice', 'echo twice', ' echo keep-this-out', 'echo "two', 'lines"'):
        _line(vm, text, prompt=r'[#>] ')
    _line(vm, 'read answer\rtyped-to-a-command')
    vm.out("echo 'echo inside-a-script' > /tmp/h.sh")
    _line(vm, 'sh /tmp/h.sh')
    saved = _saved(vm)
    check('echo first' in saved, "a typed line is saved: %r" % saved)
    check_eq(saved.count('echo twice'), 1, "a repeat of the line before")
    text = '\n'.join(saved)
    for secret in ('keep-this-out', 'typed-to-a-command', 'inside-a-script\n', 'lines"'):
        check(secret not in text, "%r was saved: %r" % (secret, saved))
    listing = vm.out('ls -la %s' % FILE).split()
    check_eq(listing[:4], ['-rw-------', '1', 'root', 'root'], "mode and owner of the file")


def test_a_later_session_has_the_lines(vm):
    _line(vm, 'echo from-the-first-session')
    _line(vm, 'su -')
    check_in('echo from-the-first-session', _line(vm, 'history'), "the history of a new session")
    _line(vm, 'exit')
    _line(vm, 'HIGHLIGHT=1')
    _line(vm, 'su -')
    _line(vm, 'HIGHLIGHT=1')
    mark = vm.mark()
    vm.send('echo from-the-f')
    time.sleep(0.8)
    check_in('irst-session', vm.since(mark), "a suggestion from the saved history")
    vm.send('\x03')
    vm.expect(r'\^C.*?# ', 5, mark=mark)
    _line(vm, 'exit')
    _line(vm, 'HIGHLIGHT=0')
    vm.reboot()
    check_in('echo from-the-first-session', _line(vm, 'history'), "the history after a restart")


test_a_later_session_has_the_lines.timeout = 120


def test_history_clear(vm):
    _line(vm, 'echo to-be-forgotten')
    _line(vm, 'history -c')
    check('to-be-forgotten' not in _line(vm, 'history'), "cleared in memory")
    check('to-be-forgotten' not in '\n'.join(_saved(vm)), "cleared on disk")
    check_eq(vm.sh('history -x')[0], 2, "a wrong option")


def test_a_grown_file_is_cut_down(vm):
    vm.out('i=0; while [ $i -lt 300 ]; do i=$((i+1)); echo "echo filler-$i-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" >> %s; done' % FILE, timeout=90)
    _line(vm, 'echo newest-line')
    size = int(vm.out('wc -c < %s' % FILE))
    check(size <= 8192 + 200, "the file has %d bytes after trimming" % size)
    saved = _saved(vm)
    check('echo newest-line' in saved and any('filler-300-' in l for l in saved), "the newest lines stay")
    check(not any('filler-1-' in l for l in saved), "the oldest go")
    check(all(l.startswith(('echo', 'cat', 'wc', 'i=0', '')) for l in saved), "no line is cut in two: %r" % saved[:3])
    check_eq(vm.sh('test -e %s.tmp' % FILE)[0], 1, "no temporary file stays")
    check_in('-rw-------', vm.out('ls -la %s' % FILE), "the mode after the rewrite")


test_a_grown_file_is_cut_down.timeout = 180


def test_a_loose_mode_is_tightened(vm):
    vm.out('chmod 644 %s' % FILE)
    _line(vm, 'echo after-chmod')
    check_in('-rw-------', vm.out('ls -la %s' % FILE), "mode after the next line")


def test_a_file_of_another_user_is_left_alone(vm):
    vm.out('useradd bob')
    vm.out('echo "echo planted-by-root" > /home/bob/.sh_history; chmod 666 /home/bob/.sh_history')
    _line(vm, 'su - bob', prompt=r'\$ ')
    try:
        check('planted-by-root' not in _line(vm, 'history', prompt=r'\$ '), "another user's file is loaded")
        _line(vm, 'echo bobs-line', prompt=r'\$ ')
    finally:
        _line(vm, 'exit')
    check_eq(vm.out('cat /home/bob/.sh_history'), 'echo planted-by-root\n', "another user's file is written")


def test_something_else_at_the_path(vm):
    vm.out('rm /root/.sh_history; mkdir /root/.sh_history')
    _line(vm, 'su -')
    check_in('still-works', _line(vm, 'echo still-works'))
    _line(vm, 'exit')
    vm.out('rmdir /root/.sh_history')


def test_a_full_disk(vm):
    vm.disk_mb = 16
    vm.boot(fresh_disk=True)
    vm.sh('cat /dev/zero > /root/big', timeout=90)
    vm.sh('echo x > /root/one-more')
    check_in('on-a-full-disk\n', _line(vm, 'echo on-a-full-disk'))
    check_in('echo on-a-full-disk', _line(vm, 'history'), "kept in memory")
    vm.sh('rm -f /root/big /root/one-more')


test_a_full_disk.timeout = 200
