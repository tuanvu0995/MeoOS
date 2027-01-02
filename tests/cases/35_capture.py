"""The Capture app (docs/apps/capture-design.md): the shortcuts, the bar, and a picture of the screen, of an area and
of a window, each saved as a PNG. The screen dumps are the pictures for the design check. The permission rule
and what a capture must never show are in tools/capture-qemu-test.py."""
import re
import time
from c3test import *

# Places on the bar, from its window's top left corner. The app draws its own text, which the toolkit's text
# dump (vm.find_text) does not see.
BAR_W = 588
# The Picture and Video control with its separator. A system that cannot record (the amd64 build has no encoder:
# rust/c3apps/src/bin/capture/main.rs, VIDEO) leaves it out, and what comes after it moves left by as much.
KINDS_W = 588 - 424
OPTIONS = (467, 13)
WINDOW = (157, 13)
AREA = (222, 13)
VIDEO = (378, 13)
CAPTURE = (BAR_W - 30, 13)


def _bar(vm):
    """The control bar's window, or None."""
    return next((w for w in vm.windows() if w.title == 'Capture'), None)


def _setting(vm, key, default):
    status, text = vm.sh('settings get %s' % key)
    words = text.split()
    return int(words[-1]) if status == 0 and words and words[-1].isdigit() else default


def _area(vm):
    """(left, right, bottom) of the work area: the screen beside a dock that does not stay hidden."""
    w, h = vm.screen
    if _setting(vm, 'dock.hide', 1) == 2:
        return 0, w, h
    thick = (40 if _setting(vm, 'dock.size', 1) else 24) + 1
    edge = _setting(vm, 'dock.edge', 1)
    return (thick, w, h) if edge == 0 else (0, w - thick, h) if edge == 2 else (0, w, h - thick)


def _records(vm):
    return vm.arch.UNAME[0] != 'amd64'


def _bar_w(vm):
    return BAR_W if _records(vm) else BAR_W - KINDS_W


def _click_bar(vm, at):
    """Click a place of the bar. It is centred 24 px above the bottom of the work area, as a window of its own
    or drawn on the overlay."""
    left, right, bottom = _area(vm)
    x = at[0] - (KINDS_W if at in (OPTIONS, CAPTURE) and not _records(vm) else 0)
    vm.click(left + (right - left - _bar_w(vm)) // 2 + x, bottom - 24 - 28 + at[1])


def _shots(vm):
    """Where the pictures of whoever is signed in on the desktop go (vm.sign_in picks the account)."""
    home = '/root' if vm.desktop_user == 'root' else '/home/%s' % vm.desktop_user
    return home + '/Pictures/Screenshots'


def _pictures(vm):
    status, text = vm.sh('ls %s' % _shots(vm))
    return [w for w in text.split() if w.endswith('.png')] if status == 0 else []


def _size(vm, name):
    """(width, height) from the IHDR chunk of a saved picture."""
    b = [int(v, 16) for v in vm.out('od -A n -t x1 -j 16 -N 8 %s/%s' % (_shots(vm), name)).split()]
    check_eq(len(b), 8, "the size field of the picture")
    return int.from_bytes(bytes(b[:4]), 'big'), int.from_bytes(bytes(b[4:]), 'big')


def _taken(vm, before):
    """The one picture that was added since `before`."""
    new = wait_for(lambda: [p for p in _pictures(vm) if p not in before], 15, what="a new picture")
    check_eq(len(new), 1, "pictures added")
    return new[0]


def _gone(vm):
    wait_for(lambda: _bar(vm) is None, 10, what="Capture to end")


def _bell(vm):
    """(colors, brightest) of the bell's cell in the top bar."""
    cx, cy = vm.wininfo()[1]['bell']
    img = vm.screendump()
    seen = {img.px(x, y) for x in range(cx - 8, cx + 8) for y in range(cy - 8, cy + 8)}
    return len(seen), max(sum(c) for c in seen)


def test_print_screen_opens_the_bar_and_enter_takes_the_screen(vm):
    vm.sh('rm -r %s' % _shots(vm))
    vm.sh('settings set capture.mode 0')
    vm.key('print')
    wait_for(lambda: _bar(vm), 8, what="the control bar")
    time.sleep(1)
    check_eq(_bar(vm).w, _bar_w(vm), "the width of the bar")
    before = _pictures(vm)
    vm.key('ret')
    name = _taken(vm, before)
    check_eq(_size(vm, name), vm.screen, "a picture of the whole screen")
    _gone(vm)


def test_an_area_is_drawn_and_taken(vm):
    before = _pictures(vm)
    plain = _bell(vm)
    vm.key('meta_l', 'shift', '4')
    wait_for(lambda: _bar(vm), 8, what="the overlay")
    time.sleep(1)
    colors, bright = _bell(vm)
    check(colors > 1 and bright < plain[1], "the bell is dimmed with the rest: %s, %s when not covered" % (bright, plain[1]))
    vm.drag(200, 150, 520, 390)
    time.sleep(1)
    vm.key('ret')
    name = _taken(vm, before)
    check_eq(_size(vm, name), (320, 240), "the area is as large as the drag")
    _gone(vm)
    wait_for(lambda: _bell(vm)[1] == plain[1], 8, what="the bell to come back when the overlay closed")


def test_a_window_is_picked_and_taken(vm):
    target = vm.launch('terminal')
    time.sleep(1)
    before = _pictures(vm)
    vm.key('meta_l', 'shift', '4')
    wait_for(lambda: _bar(vm), 8, what="the overlay")
    time.sleep(1)
    _click_bar(vm, WINDOW)
    x, y = target.x + target.w // 2, target.y + 60
    vm.move(x, y)
    time.sleep(1)
    vm.click(x, y)
    name = _taken(vm, before)
    w, h = _size(vm, name)
    check(w >= target.w and h > target.h, "the whole frame, title bar included: %dx%d of %s" % (w, h, target))
    _gone(vm)
    vm.close_window(target)
    vm.sh('settings set capture.mode 0')
    vm.sh('rm -r %s' % _shots(vm))


def _recording(vm):
    """Where the "Stop recording" cell of the top bar is, or None."""
    m = re.search(r'recording at=(\d+),(\d+)', vm.out('wininfo'))
    return (int(m[1]), int(m[2])) if m else None


def _videos(vm):
    status, text = vm.sh('ls %s' % _shots(vm).replace('Pictures/Screenshots', 'Videos/Recordings'))
    return [w for w in text.split() if w.endswith('.webm')] if status == 0 else []


def _recorded(vm, before):
    """The path of the one recording added since `before`, after a look at what it starts with."""
    new = wait_for(lambda: [p for p in _videos(vm) if p not in before], 15, what="a recording")
    check_eq(len(new), 1, "recordings added")
    path = _shots(vm).replace('Pictures/Screenshots', 'Videos/Recordings') + '/' + new[0]
    check_eq(vm.out('od -A n -t x1 -N 4 %s' % path).split(), ['1a', '45', 'df', 'a3'], "a WebM file")
    return path


def test_a_recording_stops_from_the_bar_and_from_the_keyboard(vm):
    if not _records(vm):
        raise Skip('this build of Capture cannot record video')
    vm.out('settings set capture.mode 0')
    vm.out('settings set capture.video 0')
    before = _videos(vm)
    vm.key('print')
    wait_for(lambda: _bar(vm), 8, what="the control bar")
    time.sleep(1)
    _click_bar(vm, VIDEO)
    vm.move(400, 300)
    time.sleep(1)
    check_eq(_bar(vm).w, BAR_W - 7, "the bar with the shorter word")
    vm.screendump('capture-bar-video')
    vm.key('ret')
    cell = wait_for(lambda: _recording(vm), 10, what="the recording cell")
    target = vm.launch('terminal')              # something changes on screen
    time.sleep(2.5)
    vm.screendump('capture-recording')
    # the cost, for the record: the CPU time of the recorder while a window is dragged for about 5 s
    def cpu():
        line = next(l for l in vm.out('ps').splitlines() if l.rstrip().endswith('capture'))
        return line.split()[-2]
    start, t0 = cpu(), time.time()
    while time.time() - t0 < 5:
        vm.drag(target.x + 200, target.y + 10, target.x + 320, target.y + 90, steps=12)
        vm.drag(target.x + 320, target.y + 90, target.x + 200, target.y + 10, steps=12)
    print('recorder CPU time %s to %s in %.1f s' % (start, cpu(), time.time() - t0))
    vm.click(*cell)
    wait_for(lambda: not _recording(vm), 10, what="the cell to go")
    wait_for(lambda: _bar(vm), 5, what="the card of the recording")
    time.sleep(0.5)
    check(not any(w.title.endswith('.webm') for w in vm.windows()), "the Video app does not open by itself")
    vm.screendump('capture-record-card')
    card = _bar(vm)
    vm.click(card.x + 40, card.y + 40)
    player = vm.wait_window('.webm', timeout=10)
    vm.close_window(player)
    first = _recorded(vm, before)
    print('recording:', vm.out('ls -l %s' % first))
    _gone(vm)

    before = _videos(vm)
    vm.key('print')
    wait_for(lambda: _bar(vm), 8, what="the control bar")
    time.sleep(1)
    _click_bar(vm, AREA)
    time.sleep(1)
    vm.drag(60, 60, 380, 300)
    time.sleep(0.5)
    vm.key('ret')
    wait_for(lambda: _recording(vm), 10, what="the recording cell")
    time.sleep(1.5)
    vm.key('print')
    wait_for(lambda: not _recording(vm), 10, what="the shortcut to stop it")
    _recorded(vm, before)
    _gone(vm)
    vm.close_window(target)

    player = vm.launch('video %s' % first)     # the system's own player reads it
    time.sleep(2)
    vm.screendump('capture-playback')
    vm.close_window(player)
    vm.out('settings set capture.video 0')
    vm.out('settings set capture.mode 0')


def test_the_dock_does_not_cover_the_bar_or_the_thumbnail(vm):
    vm.out('settings set capture.mode 0')
    vm.out('settings set dock.hide 0')
    for name, edge in (('left', 0), ('right', 2), ('bottom', 1)):
        vm.out('settings set dock.edge %d' % edge)
        time.sleep(1)
        left, right, bottom = _area(vm)
        check((left, right, bottom) != (0,) + vm.screen, "the dock on the %s takes room" % name)
        vm.key('print')
        wait_for(lambda: _bar(vm), 8, what="the control bar")
        time.sleep(1)
        bar = _bar(vm)
        check_eq((bar.x, bar.y + bar.h), (left + (right - left - _bar_w(vm)) // 2, bottom - 24),
                 "the bar in the work area, dock on the %s" % name)
        if name == 'bottom':
            vm.screendump('capture-bar-dock')
        before = _pictures(vm)
        _click_bar(vm, CAPTURE)                 # a click reaches the bar, not the dock
        _taken(vm, before)
        time.sleep(0.5)
        card = _bar(vm)
        check(card.x >= left and card.x + card.w <= right and card.y + card.h <= bottom,
              "the thumbnail in the work area, dock on the %s: %s" % (name, card))
        _gone(vm)
    vm.out('settings set dock.hide 1')
    vm.sh('rm -r %s' % _shots(vm))


def test_screenshots(vm):
    """The pictures for the design check, light and dark."""
    target = vm.launch('terminal')
    for name, dark in (('light', 0), ('dark', 1)):
        vm.out('settings set ui.dark %d' % dark)
        vm.out('settings set capture.mode 0')
        time.sleep(1)
        vm.key('print')
        wait_for(lambda: _bar(vm), 8, what="the control bar")
        time.sleep(1)
        _click_bar(vm, OPTIONS)
        time.sleep(1)
        vm.screendump('capture-options-%s' % name)
        _click_bar(vm, OPTIONS)
        time.sleep(1)
        before = _pictures(vm)
        vm.key('ret')
        _taken(vm, before)
        time.sleep(0.5)
        vm.screendump('capture-thumb-%s' % name)
        _gone(vm)

        vm.key('meta_l', 'shift', '4')
        wait_for(lambda: _bar(vm), 8, what="the overlay")
        time.sleep(1)
        vm.drag(120, 90, 440, 330)          # outside the remembered area: a new one
        time.sleep(1)
        vm.screendump('capture-area-%s' % name)
        _click_bar(vm, WINDOW)
        vm.move(target.x + target.w // 2, target.y + 60)
        time.sleep(1)
        vm.screendump('capture-window-%s' % name)
        vm.key('esc')
        _gone(vm)

        vm.out('settings set capture.mode 0')
        vm.out('settings set capture.timer 3')
        vm.key('print')
        wait_for(lambda: _bar(vm), 8, what="the control bar")
        time.sleep(1)
        before = _pictures(vm)
        vm.key('ret')
        time.sleep(1.5)
        vm.screendump('capture-countdown-%s' % name)
        _taken(vm, before)
        vm.out('settings set capture.timer 0')
        _gone(vm)
    vm.out('settings set ui.dark 0')
    vm.close_window(target)
    vm.sh('rm -r %s' % _shots(vm))
