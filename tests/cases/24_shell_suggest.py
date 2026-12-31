"""Colours, the grey suggestion and Tab at the prompt.

The serial console is plain unless HIGHLIGHT=1, which most of these tests set. What the shell writes is fed to
the terminal model of tests/shell-wrap.py, which keeps the colour of every cell."""
import importlib.util
import os
import re
import time
from c3test import *

_spec = importlib.util.spec_from_file_location(
    'shellwrap', os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'shell-wrap.py'))
_wrap = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_wrap)

RIGHT, LEFT, END, WORD = '\x1b[C', '\x1b[D', '\x1b[F', '\x1b[1;5C'
GREEN, RED, YELLOW, CYAN, MAGENTA, BLUE, UNDERLINE, GREY = 32, 31, 33, 36, 35, 34, 4, 90


def _quiet(vm, mark, settle=0.3):
    """What arrived since mark, once nothing more does"""
    size = -1
    while size != vm.mark():
        size = vm.mark()
        time.sleep(settle)
    return vm.since(mark)


def _type(vm, keys):
    """Keys sent one by one, as a person types them; returns what the shell wrote"""
    mark = vm.mark()
    for part in re.findall(r'\x1b\[[0-9;]*[A-Za-z~]|.', keys, re.S):
        vm.send(part)
        time.sleep(0.02)
    return _quiet(vm, mark)


def _screen(vm, keys):
    """The screen after Ctrl-L and keys: the model, the text of the line (grey included), the typed part"""
    scr = _wrap.Screen(200)
    scr.feed(_type(vm, '\x0c' + keys))
    return scr


def _colour_of(scr, text):
    """The colours of the cells where `text` stands on the first row"""
    at = scr.rows()[0].index(text)
    return {scr.colour[(0, at + i)] for i, ch in enumerate(text) if ch != ' '}


def _line(scr, grey=True):
    return scr.rows(grey)[0].split('# ', 1)[1].rstrip() if '# ' in scr.rows(grey)[0] else ''


def _give_up(vm):
    mark = vm.mark()
    vm.send('\x03')
    vm.expect(r'\^C\r?\n.*?[#$] ', 5, mark=mark, what="a new prompt")


def _run(vm, keys=''):
    """Type keys and Enter; returns the output of the command that ran"""
    _type(vm, keys)
    mark = vm.mark()
    vm.send('\r')
    vm.expect(r'[#$] ', 10, mark=mark, what="the prompt after the command")
    out = _quiet(vm, mark).replace('\r', '')
    return re.sub(r'\x1b\[[0-9;]*[A-Za-z]', '', out[out.find('\n') + 1:out.rfind('\n') + 1])


def test_the_serial_console_is_plain_by_default(vm):
    raw = _type(vm, 'echo plain $HOME "x" | wc')
    check('\x1b' not in raw, "escape sequences on the serial console without HIGHLIGHT: %r" % raw)
    _give_up(vm)


def test_colours(vm):
    vm.out('HIGHLIGHT=1')
    scr = _screen(vm, 'echo \'one\' "two $HOME" | grep x > /etc # note')
    check_eq(_colour_of(scr, 'echo'), {GREEN}, "a command")
    check_eq(_colour_of(scr, "'one'"), {YELLOW}, "a quoted string")
    check_eq(_colour_of(scr, '$HOME'), {MAGENTA}, "a variable in a string")
    check_eq(_colour_of(scr, '|'), {CYAN}, "a pipe")
    check_eq(_colour_of(scr, 'grep'), {GREEN}, "the command after the pipe")
    check_eq(_colour_of(scr, '>'), {CYAN}, "a redirection")
    check_eq(_colour_of(scr, '/etc'), {UNDERLINE}, "a path that exists")
    check_eq(_colour_of(scr, '# note'), {BLUE}, "a comment")
    _give_up(vm)
    check_eq(_colour_of(_screen(vm, 'nosuchthing /nope'), 'nosuchthing'), {RED}, "an unknown command")
    _give_up(vm)
    check_eq(_colour_of(_screen(vm, 'unam'), 'unam'), {0}, "a command name not finished yet")
    _give_up(vm)


def test_a_plain_character_is_one_byte(vm):
    _type(vm, 'echo zq')
    check_eq(_type(vm, 'j'), 'j', "what one more letter of an argument sends")
    _give_up(vm)


def test_history_suggestion(vm):
    _run(vm, 'echo suggested-words one/two')
    scr = _screen(vm, 'echo sugg')
    check_eq(_line(scr), 'echo suggested-words one/two', "the grey text behind the typed part")
    check_eq(_line(scr, grey=False), 'echo sugg', "the typed part")
    check_eq(_colour_of(scr, 'ested-words'), {GREY}, "the colour of the suggestion")
    check_eq(_run(vm), 'sugg\n', "Enter runs what was typed, never the grey text")
    for key in (RIGHT, END, '\x05', '\x06'):
        _screen(vm, 'echo suggested-w')
        _type(vm, key)
        check_eq(_run(vm), 'suggested-words one/two\n', "the whole suggestion taken with %r" % key)
    _screen(vm, 'echo sugg')
    _type(vm, WORD)
    check_eq(_run(vm), 'suggested-words\n', "one word of the suggestion")
    _screen(vm, 'echo suggested-words ')
    _give_up(vm)


def test_right_and_end_inside_the_line_only_move(vm):
    _screen(vm, 'echo abc' + LEFT * 2)
    _type(vm, RIGHT + 'X')
    check_eq(_run(vm), 'abXc\n', "Right in the middle of a line")


def test_tab_completes_paths_and_quotes(vm):
    vm.out('mkdir -p /tmp/c/sub; echo spaced > "/tmp/c/with space"; echo utf > /tmp/c/café-ü; '
           'echo 1 > /tmp/c/ab1; echo 2 > /tmp/c/ab2; echo odd > "/tmp/c/odd (1) \\$x"')
    check_eq(_run(vm, 'cat /tmp/c/wi\t'), 'spaced\n', "a name with a space")
    check_eq(_run(vm, 'cat /tmp/c/od\t'), 'odd\n', "a name with brackets and a dollar sign")
    check_eq(_run(vm, 'cat "/tmp/c/od\t'), 'odd\n', "the same inside double quotes")
    check_eq(_run(vm, "cat '/tmp/c/wi\t"), 'spaced\n', "a name inside single quotes")
    check_eq(_run(vm, 'cat /tmp/c/caf\t'), 'utf\n', "a UTF-8 name")
    check_eq(_run(vm, 'ls /tmp/c/su\t'), '', "a directory gets a slash")
    _type(vm, 'cat /tmp/c/a\t')                                  # the common part: ab
    listing = _type(vm, '\t')
    check(re.search(r'ab1\s+ab2', listing), "a second Tab lists the choices: %r" % listing)
    check_eq(_run(vm, '2'), '2\n', "the line is still there after the list")


def test_tab_completes_commands_and_options(vm):
    check_eq(_run(vm, 'unam\t'), _run(vm, 'uname'), "a command name")
    _type(vm, 'ls -')
    _type(vm, '\t')
    listing = _type(vm, '\t')
    check(re.search(r'-a\s+-l', listing), "the options of ls: %r" % listing)
    _give_up(vm)


def test_a_name_cannot_send_escape_sequences(vm):
    vm.out('mkdir /tmp/e; echo x > /tmp/e/$(echo -e "z\\033q")')
    raw = _type(vm, 'cat /tmp/e/z') + _type(vm, '\t') + _type(vm, '\t')
    check('\x1bq' not in raw, "a file name reached the terminal unfiltered: %r" % raw)
    _give_up(vm)


def test_what_a_command_reads_is_never_suggested(vm):
    _type(vm, 'read secret\r')
    _type(vm, 'hunter2-secret\r')
    scr = _screen(vm, 'hunter')
    check_eq(_line(scr), 'hunter', "a line a command read is suggested at the prompt")
    _give_up(vm)


def test_a_pasted_line(vm):
    word = 'pasted-' + 'abcdefgh' * 12
    mark = vm.mark()
    vm.send('echo %s\r' % word)
    vm.expect(r'\r?\n%s\r?\n' % word, 10, mark=mark, what="the output of the pasted line")
    raw = _quiet(vm, mark)
    check(len(raw) < 4 * len(word) + 200, "%d bytes written for a pasted line of %d" % (len(raw), len(word)))


def test_the_shells_stack(vm):
    used = [(int(m.group(1)), int(m.group(2)))
            for m in re.finditer(r'(\d+)/(\d+)\s+\S+\s+sh$', vm.out('ps'), re.M)]
    check(used, "no shell in ps")
    vm.note("stack of the shells: %s" % used)
    check(all(u < s * 3 // 4 for u, s in used), "a shell used more than three quarters of its stack: %s" % used)


def test_highlight_off(vm):
    vm.out('HIGHLIGHT=0')
    raw = _type(vm, 'echo plain | wc')
    check('\x1b' not in raw, "escape sequences with HIGHLIGHT=0: %r" % raw)
    _give_up(vm)


def test_the_terminal_app(vm):
    vm.sh('session login root -n')
    w = vm.launch('terminal', 'Terminal')
    time.sleep(1.0)
    vm.type('echo from-history')
    vm.key('ret')
    time.sleep(0.5)
    vm.type('echo from')
    time.sleep(0.8)
    vm.screendump('terminal-suggest')
    check(vm.window('Terminal') is not None, "the Terminal window is gone")


def test_resize_while_typing_with_colours(vm):
    # The Terminal draws with glyphs of its own: the screenshots are for a person, the file shows that what was
    # typed across the resize is what ran. tests/shell-wrap.py --colour checks the rows stay joinable.
    w = vm.window('Terminal')
    vm.key('ctrl', 'c')
    time.sleep(0.3)
    words = 'echo ' + 'r' * 40 + ' ' + 's' * 30
    vm.type(words)
    time.sleep(0.8)
    vm.screendump('resize-wide-before')
    vm.drag(w.x + w.w - 2, w.y + w.h - 2, w.x + 330, w.y + w.h - 2)
    time.sleep(1.0)
    vm.type('ttttttttt')
    time.sleep(0.8)
    vm.screendump('resize-narrow')
    narrow = vm.window('Terminal')
    vm.drag(narrow.x + narrow.w - 2, narrow.y + narrow.h - 2, narrow.x + 640, narrow.y + narrow.h - 2)
    time.sleep(1.0)
    vm.type(' > /tmp/resized')
    time.sleep(0.8)
    vm.screendump('resize-wide-again')
    vm.key('ret')
    wanted = ('r' * 40 + ' ' + 's' * 30 + 'ttttttttt\n')
    check_eq(wait_for(lambda: vm.sh('test -s /tmp/resized')[0] == 0 and vm.out('cat /tmp/resized'), 8,
                      what="the command to write its file"), wanted, "what ran after two resizes")
