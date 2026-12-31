"""Save as with formats (meokit::chooser::choose_save_as): the name follows the format and the other way round,
and the asker gets the path, the format and the quality. The asker is the test program `saveprobe`."""
import time

from c3test import *


def _ask(vm, args):
    mark = vm.mark()
    vm.sh('saveprobe %s &' % args)
    w = vm.wait_window('Save as', timeout=30)
    vm.wait_text('Format', w, timeout=15)
    time.sleep(.5)                                              # the chooser takes no input for its first 300 ms
    return w, mark


def _answer(vm, mark):
    return vm.expect(r'saveprobe: ([^\r\n]*)', 15, mark=mark, what="the probe's answer").group(1)


def test_the_name_follows_the_format(vm):
    vm.need_hooks()
    w, mark = _ask(vm, 'lake.jpg 0 85')
    check(vm.has_text('Quality', w), "no quality for JPEG")
    vm.screendump('jpeg')
    vm.click_text('PNG', w)
    check(vm.wait_text('lake.png', w, exact=False), "the ending did not follow the format")
    check(not vm.has_text('Quality', w), "a quality for PNG")
    vm.screendump('png')
    vm.key('ret')                                               # Enter saves from the format too
    check_in('lake.png format=1', _answer(vm, mark))
    vm.sh('settings set ui.dark 1', ok=True)                    # pictures of both states in the dark look too
    w, mark = _ask(vm, 'lake.jpg 0 85')
    vm.screendump('jpeg-dark')
    vm.click_text('PNG', w)
    wait_for(lambda: not vm.has_text('Quality', w), 6, what="PNG chosen")
    vm.screendump('png-dark')
    vm.key('esc')
    check_eq(_answer(vm, mark), 'cancelled')
    vm.sh('settings set ui.dark 0', ok=True)


def test_an_ending_is_added_and_quality_is_returned(vm):
    w, mark = _ask(vm, 'a.b 0 85')
    vm.key('tab')                                               # the format
    vm.key('tab')                                               # the quality
    vm.key('left')
    vm.key('ret')
    got = _answer(vm, mark)
    check_in('a.b.jpg format=0 quality=84', got)


def test_typing_a_listed_ending_switches_the_format_and_escape_cancels(vm):
    w, mark = _ask(vm, 'x 0 85')
    vm.key('ctrl', 'a')
    vm.type('y.png')
    wait_for(lambda: not vm.has_text('Quality', w), 6, what="PNG chosen by the ending")
    vm.key('esc')
    check_eq(_answer(vm, mark), 'cancelled')


def test_the_replace_question_names_the_final_file(vm):
    vm.sh('mkdir -p /root/Documents; echo old > /root/Documents/old.jpg', ok=True)
    w, mark = _ask(vm, 'old 0 85')
    vm.key('ret')
    check(vm.wait_text('Replace old.jpg?', timeout=10), "the question does not name old.jpg")
    vm.key('esc')                                               # Esc answers the question with Cancel
    wait_for(lambda: not vm.has_text('Replace old.jpg?'), 6, what="the question to close")
    time.sleep(.5)
    vm.key('esc')                                               # and then ends the chooser
    check_eq(_answer(vm, mark), 'cancelled')
