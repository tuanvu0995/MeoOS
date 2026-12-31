"""vi draws on the alternate screen and leaves it again; resizing a Terminal while a line is typed."""
import time
from c3test import *

ENTER, LEAVE = '\x1b[?1049h', '\x1b[?1049l'


def test_vi_uses_the_alternate_screen(vm):
    mark = vm.mark()
    vm.send('vi /tmp/vi-test\r')
    vm.expect(r'0,|1,1', 10, mark=mark, what="vi's status line")
    vm.send('ihello\x1b')
    time.sleep(0.5)
    vm.send(':wq\r')
    vm.expect(r'\x1b\[\?1049l.*?# ', 10, mark=mark, what="the end of vi")
    out = vm.since(mark)
    check(out.count(ENTER) == 1 and out.count(LEAVE) == 1, "once in, once out: %r" % out[:200])
    check(out.index(ENTER) < out.index(LEAVE), "in before out")
    check_eq(vm.out('cat /tmp/vi-test'), 'hello\n', "what vi wrote")


def test_no_alternate_screen_without_a_terminal(vm):
    check(ENTER not in vm.sh('vi /tmp/vi-test > /tmp/vi-out')[1], "vi with its output redirected")
    check_eq(vm.sh('grep -c 1049 /tmp/vi-out')[1], '0\n', "nothing was sent into the file")


def test_typing_after_a_resize(vm):
    vm.sh('session login root -n')
    w = vm.launch('terminal', 'Terminal')
    time.sleep(1.0)
    vm.type('echo one two three four five six seven eight nine ten eleven twelve thirteen')
    time.sleep(0.8)
    vm.screendump('resize-before')
    vm.drag(w.x + w.w - 2, w.y + w.h - 2, w.x + 330, w.y + w.h - 2)
    time.sleep(1.0)
    vm.type(' END')
    time.sleep(0.8)
    vm.screendump('resize-after')
    vm.notes.append("window %s, then %s" % ((w.w, w.h), vm.window('Terminal') and (vm.window('Terminal').w,
                                                                                    vm.window('Terminal').h)))
