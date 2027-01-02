"""Calculator: the empty bill, lines and the total, the typed line's value, a line that cannot be added, Clear all
and Undo, Copy and Copy total, Export CSV, a long bill that scrolls, the menus.

With C3_SHOTS=<folder> every state is also saved there as a picture, in the dark and the light theme
(docs/apps/calculator.md, "Pictures")."""
import os
import time
from c3test import *
from c3test.vm import Image

CSV = '/root/bill.csv'
BILL = ('10/2+5', '49.99*3', '10.25*5')


def quit_app(vm):
    vm.sh('killall calculator', ok=True)
    wait_for(lambda: vm.window('Calculator') is None, 8, what="Calculator to end")


def start(vm):
    if vm.window('Calculator'):
        quit_app(vm)
    w = vm.launch('calculator', 'Calculator')
    vm.wait_text('0 lines', w, timeout=20)
    return w


def enter(vm, line):
    vm.type(line)
    vm.key('ret')


def menu(vm, title, item):
    vm.click_text(title)
    time.sleep(.3)
    vm.click_text(item)
    time.sleep(.3)


def shot(vm, name, w=None):
    """With C3_SHOTS set: the window (or the whole screen) as <name>-<theme>.png, in both themes."""
    folder = os.environ.get('C3_SHOTS')
    if not folder:
        return
    os.makedirs(folder, exist_ok=True)
    for theme, dark in (('dark', 1), ('light', 0)):
        vm.out('settings set ui.dark %d' % dark)
        time.sleep(1.0)
        img = vm.screendump()
        if w:
            w = vm.window(pid=w.pid)
            x, y, cw, ch = w.x - 8, w.y - 8, w.w + 16, w.h + w.top + 16
            img = Image(cw, ch, img.crop_bytes(x, y, cw, ch))
        img.save_png(os.path.join(folder, '%s-%s.png' % (name, theme)))
    vm.out('settings set ui.dark 1')
    time.sleep(.5)


def test_empty_bill(vm):
    w = start(vm)
    vm.wait_text('0.00', w)
    vm.wait_text('Copy', w)
    shot(vm, 'empty', w)


def test_lines_and_total(vm):
    w = start(vm)
    for line in BILL:
        enter(vm, line)
    vm.wait_text('211.22', w)
    vm.wait_text('3 lines', w)
    for text in ('10/2+5', '10.00', '149.97', '51.25'):
        vm.wait_text(text, w)
    vm.type('-')                        # on an empty line: the operator
    enter(vm, '20')
    vm.type('*')
    enter(vm, '1.1')
    vm.wait_text('210.34', w)
    vm.wait_text('5 lines', w)
    vm.type('(3+4)*2')
    vm.wait_text('14.00', w)            # the typed line's value, not yet in the total
    check(vm.find_text('210.34', w), "the typed line changed the total")
    shot(vm, 'typing', w)
    vm.key('backspace')
    time.sleep(.5)
    check(not vm.find_text('14.00', w), "a line that cannot be read showed a value")


def test_bad_line_stays(vm):
    w = start(vm)
    for line in BILL:
        enter(vm, line)
    enter(vm, '12/0')
    vm.wait_text('Cannot divide by zero.', w)
    vm.wait_text('12/0', w)
    vm.wait_text('3 lines', w)
    shot(vm, 'error', w)
    vm.key('backspace')
    vm.wait_text('12/', w)
    time.sleep(.3)
    check(not vm.find_text('Cannot divide by zero.', w), "the message stayed after the line was changed")


def test_clear_all_and_undo(vm):
    w = start(vm)
    for line in BILL:
        enter(vm, line)
    vm.wait_text('211.22', w)
    vm.key('esc')
    vm.wait_text('0 lines', w)
    vm.key('ctrl', 'z')
    vm.wait_text('3 lines', w)
    vm.wait_text('211.22', w)
    vm.key('ctrl', 'shift', 'z')
    vm.wait_text('0 lines', w)
    menu(vm, 'Edit', 'Undo')
    vm.wait_text('211.22', w)


def test_copy_and_paste(vm):
    w = start(vm)
    for line in BILL:
        enter(vm, line)
    vm.click_text('Copy', w)
    vm.wait_text('Copied', w)
    shot(vm, 'copied', w)
    vm.key('ctrl', 'shift', 'c')        # Copy total
    vm.key('ctrl', 'v')                 # into the typed line
    vm.wait_text('211.22', w, nth=1)
    vm.key('ret')
    vm.wait_text('422.44', w)
    vm.wait_text('Copy', w, timeout=8)  # "Copied" goes back


def test_export_csv(vm):
    w = start(vm)
    vm.sh('rm -f %s' % CSV, ok=True)
    enter(vm, '10/2+5')
    vm.type('*')
    enter(vm, 'max(1, 2)')
    vm.wait_text('20.00', w)
    menu(vm, 'File', 'Export CSV...')
    time.sleep(1.5)
    vm.key('ret')
    wait_for(lambda: vm.sh('test -f %s' % CSV)[0] == 0, 10, what="the exported file")
    check_eq(vm.out('cat %s' % CSV), 'name,op,calc,value\n1,+,10/2+5,10.00\n2,*,"max(1, 2)",2.00\n,,Total = ,20.00\n')
    vm.sh('rm -f %s' % CSV, ok=True)


def test_long_bill_scrolls(vm):
    w = start(vm)
    for i in range(1, 31):
        enter(vm, '%d.5' % i)
    vm.wait_text('30 lines', w, timeout=10)
    vm.wait_text('480.00', w)           # 1.5 + ... + 30.5: the total stays in sight
    vm.wait_text('30.50', w)            # and so does the newest line
    check(not vm.find_text('1.50', w), "the bill did not scroll to its end")
    shot(vm, 'long', w)


def test_menus(vm):
    w = start(vm)
    for line in BILL:
        enter(vm, line)
    for title, item in (('File', 'Export CSV...'), ('Edit', 'Copy total'), ('Help', 'About Calculator')):
        vm.click_text(title)
        vm.wait_text(item)
        shot(vm, 'menu-' + title.lower())
        vm.key('esc')
        time.sleep(.3)
    check(vm.find_text('211.22', w), "Esc that closed a menu cleared the bill")
    quit_app(vm)
