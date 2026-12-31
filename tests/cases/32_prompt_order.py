"""A trusted prompt stays on top and keeps the keyboard when the user clicks a window that has a question over
it: the pair rises together, and neither may end up above the prompt. The pointer and the keys here come through
the virtio input devices, as a user's do.

The windows are those of `gtest inj win`, which a TEST=1 build has; the tests are skipped in an image built
without it."""
import re
import time

from c3test import *


def _window(vm, name, colour, mode=''):
    mark = vm.mark()
    vm.send('gtest inj win %s %s %s &\r' % (name, colour, mode))
    # its own line, which wininfo would otherwise take for one of its windows
    vm.expect(r'win %s id=\d+' % name, 10, mark=mark, what='window %s' % name)
    time.sleep(.5)
    return vm.window(name)


def _order(vm):
    """Titles back to front, and the title of the window with the keyboard."""
    wins = vm.windows()
    return [w.title for w in wins], next((w.title for w in wins if w.focus), None)


def _ready(vm):
    """Skip unless the image has `gtest inj`; then make sure the desktop is signed in."""
    if 'dropped=' not in vm.sh('gtest inj dropped')[1]:
        raise Skip('the image has no gtest inj (not a TEST=1 build): the prompt order is NOT checked')
    vm.sign_in()


def test_a_click_on_a_window_with_a_question_does_not_cover_the_prompt(vm):
    time.sleep(3)
    _ready(vm)
    app = _window(vm, 'app', '00ff00')
    _window(vm, 'question', '0000ff', 'over=%d' % app.id)
    prompt = _window(vm, 'prompt', 'ff0000', 'trusted')
    time.sleep(.5)
    titles, focus = _order(vm)
    check_eq((titles[-1], focus), ('prompt', 'prompt'), "on top and focused after the prompt opened")
    question = vm.window('question')
    x, y = question.x + 10, question.y + question.top + question.h - 10        # left of the prompt
    check(x < prompt.x, "the question has no part beside the prompt to click")
    vm.click(x, y)
    time.sleep(.5)
    titles, focus = _order(vm)
    check_eq(titles[-1], 'prompt', "on top after a click on the window with a question")
    check_eq(focus, 'prompt', "who has the keyboard after that click")
    mark = vm.mark()
    vm.key('a')
    time.sleep(.5)
    said = vm.since(mark)
    check(re.search(r'ev prompt [^\n]*c=61', said), "the prompt did not get the key")
    check(not re.search(r'ev (question|app) [^\n]*c=61', said), "a window under the prompt got the key")
    # nothing under the prompt: the empty desktop takes the keyboard from no one either
    vm.click(700, 500)
    time.sleep(.3)
    check_eq(_order(vm)[1], 'prompt', "who has the keyboard after a click on the desktop")
    vm.close_all_windows()


def test_a_question_over_a_prompt_is_kept_like_the_prompt(vm):
    _ready(vm)
    vm.close_all_windows()
    app = _window(vm, 'app2', '00ff00')
    prompt = _window(vm, 'prompt2', 'ff0000', 'trusted')
    _window(vm, 'over2', 'ff00ff', 'over=%d' % prompt.id)
    titles, focus = _order(vm)
    check_eq(titles[-1], 'over2', "a question over a prompt stands over it")
    over = vm.window('over2')
    vm.click(over.x + over.w // 2, over.y + over.top + over.h // 2)
    time.sleep(.3)
    check_eq(_order(vm)[1], 'over2', "the question of the prompt takes the keyboard")
    vm.click(app.x + 10, app.y + app.top + 10)                  # beside the prompt
    time.sleep(.3)
    titles, focus = _order(vm)
    check_eq((titles[-1], focus), ('over2', 'over2'), "after a click on an ordinary window")
    vm.close_all_windows()


def test_a_window_is_minimized_only_after_the_prompt_over_it_is_gone(vm):
    _ready(vm)
    vm.close_all_windows()
    app = _window(vm, 'app3', '00ff00')
    prompt = _window(vm, 'prompt3', 'ff0000', 'prompt=%d' % app.id)
    time.sleep(.3)
    vm.click(*vm.window('app3').minimize)
    time.sleep(.8)
    check(not vm.window('app3').minimized, "the window was minimized under a prompt that is not answered")
    check(not vm.window('prompt3').minimized, "the prompt was minimized")
    check_eq(_order(vm), (['app3', 'prompt3'], 'prompt3'), "order and keyboard afterwards")
    vm.sh('gtest inj close %d' % prompt.id)
    wait_for(lambda: 'prompt3' not in _order(vm)[0], 5, what="the prompt to close")
    vm.click(*vm.window('app3').minimize)
    time.sleep(.8)
    check(vm.window('app3').minimized, "the window was not minimized after the prompt was gone")
    vm.close_all_windows()
