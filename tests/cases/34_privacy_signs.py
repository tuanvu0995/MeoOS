"""The privacy signs of the top bar and the lock screen (docs/ui/privacy-indicator.md). Nothing in a test machine
records, so the state is set with the hook `privsign` of a TEST=1 build."""
import time
from c3test import *

CELL, BAR, GAP = 24, 24, 2
RED = (0xBF, 0x61, 0x6A)                        # UI_DS_RED (sdk/include/uitheme.h)
CAMERA, MICROPHONE, SCREEN = 0, 1, 2
USES = (('camera', 'notes'), ('microphone', 'music'), ('screen', 'recorder'))


def _signs(vm):
    """[(kind, x of the cell)] from left to right."""
    return sorted(((k, x - w // 2) for k, (x, _), w in vm.wininfo()[1]['signs']), key=lambda s: s[1])


def _bell(vm):
    return vm.wininfo()[1]['bell'][0]


def _popup(vm):
    return vm.wininfo()[1]['popup']


def _begin(vm, kind, name):
    vm.out('privsign begin %s %s' % (kind, name))


def _end(vm, kind, name):
    vm.out('privsign end %s %s' % (kind, name))


def test_no_sign_when_nothing_records(vm):
    check_eq(_signs(vm), [], "signs after boot")


def test_signs_appear_at_the_far_left_and_move_nothing(vm):
    bell = _bell(vm)
    _begin(vm, *USES[0])
    wait_for(lambda: len(_signs(vm)) == 1, 3, what="the camera sign")
    first = bell - CELL // 2 - GAP - CELL
    check_eq(_signs(vm), [(CAMERA, first)], "one sign, left of the bell")
    wait_for(lambda: vm.screendump().px(first + 1, 1) == RED, 3, what="the red cell")
    _begin(vm, *USES[1])
    _begin(vm, *USES[2])
    wait_for(lambda: len(_signs(vm)) == 3, 3, what="three signs")
    check_eq(_signs(vm), [(SCREEN, first - 2 * (CELL + GAP)), (MICROPHONE, first - CELL - GAP), (CAMERA, first)],
             "each new sign at the far left")
    check_eq(_bell(vm), bell, "the bell stays")


def test_the_popup_lists_the_apps_and_follows(vm):
    x = _signs(vm)[0][1]
    vm.click(x + CELL // 2, BAR // 2)
    check_eq(_popup(vm), POPUP_PRIVACY, "popup after a click on a sign")
    for name in ('Notes', 'Music', 'recorder'):     # the menu's name of an app it knows, else as reported
        vm.wait_text(name)
    _begin(vm, 'camera', 'scanner')
    vm.wait_text('scanner')                         # the open popup follows
    _end(vm, 'camera', 'scanner')
    wait_for(lambda: not vm.has_text('scanner'), 6, what="the row to go after the hold time")
    vm.key('esc')
    check_eq(_popup(vm), POPUP_NONE, "Esc closes it")
    vm.click(x + CELL // 2, BAR // 2)
    vm.click(x + CELL // 2, BAR // 2)
    check_eq(_popup(vm), POPUP_NONE, "a second click closes it")


def test_a_sign_is_held_then_goes(vm):
    x = _signs(vm)[0][1]
    vm.click(x + CELL // 2, BAR // 2)
    t0 = time.time()
    for use in USES:
        _end(vm, *use)
    check(len(_signs(vm)) == 3 or time.time() - t0 > 1.5, "the signs stay for a moment after the last end")
    wait_for(lambda: _signs(vm) == [], 6, what="the signs to go")
    check_eq(_popup(vm), POPUP_NONE, "the empty popup closes")
    wait_for(lambda: vm.screendump().px(_bell(vm) - CELL, 1) != RED, 3, what="the bar without the cells")


def test_a_row_opens_privacy_settings(vm):
    _begin(vm, *USES[0])
    wait_for(lambda: len(_signs(vm)) == 1, 3, what="the camera sign")
    x = _signs(vm)[0][1]
    vm.click(x + CELL // 2, BAR // 2)
    vm.click_text('Notes')
    w = vm.wait_window('System Settings')
    vm.wait_text('App permissions', w, timeout=10)
    vm.close_window(w)
    _end(vm, *USES[0])
    wait_for(lambda: _signs(vm) == [], 6, what="the sign to go")


def test_screenshots(vm):
    """The pictures for the design check, dark and light. The lock screen is last: it stays locked."""
    themes = (('dark', 1), ('light', 0))
    vm.move(400, 400)
    for name, dark in themes:
        vm.out('settings set ui.dark %d' % dark)
        _begin(vm, *USES[0])
        time.sleep(1.0)
        vm.screendump('signs-one-%s' % name)
        _begin(vm, *USES[1])
        _begin(vm, *USES[2])
        _begin(vm, 'camera', 'music')              # one app with two uses
        time.sleep(1.0)
        vm.screendump('signs-all-%s' % name)
        x = _signs(vm)[0][1]
        vm.click(x + CELL // 2, BAR // 2)
        vm.move(x + 60, BAR + 4 + CELL // 2)       # the pointer on the first row
        time.sleep(0.7)
        vm.screendump('signs-popup-%s' % name)
        vm.key('esc')
        vm.move(400, 400)
        for use in USES + (('camera', 'music'),):
            _end(vm, *use)
        wait_for(lambda: _signs(vm) == [], 6, what="the signs to go")
    for use in USES:
        _begin(vm, *use)
    vm.out('session lock')
    for name, dark in themes:
        vm.out('settings set ui.dark %d' % dark)
        time.sleep(1.5)
        img = vm.screendump('signs-lock-%s' % name)
        y = img.h - BAR + 1
        reds = sum(1 for i in range(img.w) if img.px(i, y) == RED and (i == 0 or img.px(i - 1, y) != RED))
        check_eq(reds, 3, "red cells in the bar of the lock screen, which has no power cell: the three signs")
