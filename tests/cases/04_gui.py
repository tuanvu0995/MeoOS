"""The display server: bar, start menu, quick controls and power menu, windows (focus, drag, close), pointer and keyboard input."""
import os
import re
import time
from c3test import *


def test_pointer_follows_the_tablet(vm):
    for x, y in ((100, 200), (640, 480), (5, 590)):
        vm.move(x, y)
        px, py = wait_for(lambda: vm.wininfo()[1]['pointer'] == (x, y) and (x, y), 3, what="the pointer at %d,%d" % (x, y))
    img = vm.screendump()
    arrow = _art('DEFAULT')
    # the arrow is drawn at the pointer (near the bottom of the screen: cut off there), and not after it has left
    check(_shows(img, arrow, 5, 590), "no arrow is drawn at the pointer position")
    vm.move(400, 300)
    img = vm.screendump()
    check(_shows(img, arrow, 400, 300), "the arrow did not follow the pointer")
    check(not _shows(img, arrow, 5, 590), "the pointer left a trail")


def test_bar_shows_the_memory_in_use(vm):
    # an idle desktop holds under 5 MB, which is 0.00G: some apps make the figure one that can be told apart
    windows = [vm.launch(cmd, timeout=20) for cmd in ('editor /root/bar.txt', 'explorer', 'taskmgr')]

    def same():
        shown = [t.s for t in vm.texts() if re.fullmatch(r'\d+\.\d\dG', t.s)]
        used = vm.meminfo()['MemUsed'] / (1 << 20)          # GiB; what Task Manager shows
        return shown and float(shown[-1][:-1]) >= 0.01 and abs(float(shown[-1][:-1]) - used) <= 0.011
    wait_for(same, 8, what="the bar's memory figure to be MemUsed of /proc/meminfo")
    for w in windows:
        vm.sh('kill %d' % w.pid)
    wait_for(lambda: not vm.windows(), 8, what="all windows to close")


def _wakeups_per_s(vm, seconds):
    """How often the display server's loop ran (guiperf), with nobody doing anything."""
    vm.out('guiperf reset')
    time.sleep(seconds)
    st = dict(re.findall(r'(wall_us|wakeups)=(\d+)', vm.out('guiperf')))
    return int(st['wakeups']) * 1e6 / int(st['wall_us'])


def test_an_idle_desktop_wakes_rarely_and_still_hears(vm):
    time.sleep(2)
    rate = _wakeups_per_s(vm, 8)
    vm.note('idle desktop: the display server ran %.1f times a second' % rate)
    check(rate < 10, 'the idle display server ran %.1f times a second' % rate)

    def corner():                                   # below the bar at the right, where a toast appears
        img = vm.screendump()
        return [img.px(x, y) for x in range(500, 790, 10) for y in range(40, 90, 5)]

    def bar():
        return vm.screendump().px(300, 4)

    time.sleep(1)
    quiet = corner()
    start = time.time()
    vm.out('notify send idle-wake')                 # a post from another task
    wait_for(lambda: corner() != quiet, 3, step=0.05, what='the toast')
    check(time.time() - start < 1.5, 'the toast took %.1f s' % (time.time() - start))
    wait_for(lambda: corner() == quiet, 9, what='the toast to end by itself')    # its own deadline
    light = bar()
    vm.out('settings set ui.dark 1')                # a setting changed by another task
    wait_for(lambda: bar() != light, 1.5, step=0.05, what='dark mode')
    vm.out('settings set ui.dark 0')
    wait_for(lambda: bar() == light, 1.5, step=0.05, what='light mode again')


def test_start_menu_opens_and_closes(vm):
    _, info = vm.wininfo()
    vm.click(*info['start'])
    check_eq(vm.wininfo()[1]['popup'], POPUP_START, "popup after a click on the Start button")
    labels = {t.s for t in vm.texts()}
    for want in ('Files', 'Editor', 'Task Manager', 'System Settings'):
        check(want in labels, "the Start menu has no %r item (has: %s)" % (want, sorted(labels)))
    vm.click(500, 400)                              # a click elsewhere closes it and starts nothing
    check_eq(vm.wininfo()[1]['popup'], 0, "popup after a click outside")
    check_eq(vm.windows(), [], "windows")


def test_start_menu_starts_an_app(vm):
    vm.click(*vm.wininfo()[1]['start'])
    vm.click_text('Task Manager')
    w = vm.wait_window('Task Manager')
    check(w.focus, "a new window should have the focus")
    check_eq(vm.wininfo()[1]['popup'], POPUP_NONE, "the menu should close after choosing an item")
    vm.close_window(w)
    vm.wait_no_window(pid=w.pid)
    vm.launch('counter', 'Counter')             # the window the next tests work with


def test_window_is_drawn(vm):
    w = vm.window('Counter')
    img = vm.screendump()
    check(img.colors(w.x, w.y + w.top, w.w, w.h) >= 4, "the window's content is blank")
    check(img.colors(w.x, w.y, w.w, w.top) >= 2, "the title bar is blank")
    check(vm.find_text('Counter', exact=True) is not None, "the title is not drawn")


def _tablet(vm, x, y):
    """Move the tablet to screen pixel (x, y), which may lie outside the screen. QEMU's macOS window reports such
    positions (below 0, or past the tablet's range) while a button is held and the Mac's pointer has left it."""
    w, h = vm.screen
    vm.qmp_cmd('input-send-event', events=[
        {'type': 'abs', 'data': {'axis': 'x', 'value': (x * 32768 + 16384) // w}},
        {'type': 'abs', 'data': {'axis': 'y', 'value': (y * 32768 + 16384) // h}}])
    time.sleep(0.1)


def test_drag_past_every_edge_stays_at_that_edge(vm):
    vm.out('settings set dock.hide 2')              # the limits of the screen, without the dock's strip
    if vm.window('Counter') is None:
        vm.launch('counter', 'Counter')
    w = vm.window('Counter')
    sw, sh = vm.screen
    bar = vm.wininfo()[1]['bar']
    past = {'left': (-150, 300), 'right': (sw + 150, 300), 'top': (400, -100), 'bottom': (400, sh + 100),
            'top left': (-150, -100), 'top right': (sw + 150, -100), 'bottom left': (-150, sh + 100),
            'bottom right': (sw + 150, sh + 100)}
    for where, (x, y) in past.items():
        _tablet(vm, sw // 2, sh // 2)
        w = vm.window('Counter')
        gx, gy = w.grip
        dx, dy = gx - w.x, gy - w.y
        title = w.close[1] * 2 - 2 * w.y            # the close button is in the middle of the title bar
        _tablet(vm, gx, gy)
        vm.button(True)
        _tablet(vm, sw // 2, sh // 2)
        _tablet(vm, x, y)
        px, py = min(max(x, 0), sw - 1), min(max(y, 0), sh - 1)
        want = (min(max(px - dx, 40 - w.w), sw - 40), min(max(py - dy, bar), sh - title))
        held, pointer = vm.window('Counter'), vm.wininfo()[1]['pointer']
        vm.button(False)
        time.sleep(0.15)
        after = vm.window('Counter')
        check_eq(pointer, (px, py), "pointer past the %s edge" % where)
        check_eq((held.x, held.y), want, "window while dragged past the %s edge" % where)
        check_eq((after.x, after.y), want, "window after the release past the %s edge" % where)
        _tablet(vm, after.grip[0] if 0 <= after.grip[0] < sw else after.x + after.w - 10 if after.x < 0 else after.x + 90, after.close[1])
        vm.button(True)                             # back to the middle for the next edge
        _tablet(vm, sw // 2, sh // 3)
        vm.button(False)
        time.sleep(0.15)
    vm.out('settings set dock.hide 1')


def _grip(w, edge):
    """A point in the grab area of 'edge' (letters of l r t b) just outside the window's frame."""
    x = w.x - 3 if 'l' in edge else w.x + w.w + 2 if 'r' in edge else w.x + w.w // 2
    y = w.y - 3 if 't' in edge else w.y + w.top + w.h + 2 if 'b' in edge else w.y + (w.top + w.h) // 2
    return x, y


def _pull(vm, title, edge, dx, dy):
    """Drag the edge by (dx, dy); returns the window's (x, y, w, h) while the button is held and after."""
    gx, gy = _grip(vm.window(title), edge)
    _tablet(vm, gx, gy)
    vm.button(True)
    for i in (1, 2, 3):
        _tablet(vm, gx + dx * i // 3, gy + dy * i // 3)
    time.sleep(0.4)
    w = vm.window(title)
    held = (w.x, w.y, w.w, w.h)
    vm.button(False)
    time.sleep(0.4)
    w = vm.window(title)
    return held, (w.x, w.y, w.w, w.h)


def _place(vm, title, x, y):
    w = vm.window(title)
    gx, gy = w.grip
    vm.drag(gx, gy, gx + x - w.x, gy + y - w.y)


def _fresh_counter(vm):
    """A Counter window as it opens; the tests after these rely on one."""
    if vm.window('Counter') is not None:
        vm.close_window(vm.window('Counter'))
        vm.wait_no_window(title='Counter')
    vm.launch('counter', 'Counter')


def test_resize_by_every_edge_and_corner(vm):
    _fresh_counter(vm)
    _place(vm, 'Counter', 200, 120)
    for edge in ('l', 'r', 't', 'b', 'lt', 'rt', 'lb', 'rb'):
        w = vm.window('Counter')
        x, y, cw, ch = w.x, w.y, w.w, w.h
        dx = -40 if 'l' in edge else 40 if 'r' in edge else 0
        dy = -30 if 't' in edge else 30 if 'b' in edge else 0
        want = (x + min(dx, 0), y + min(dy, 0), cw + abs(dx), ch + abs(dy))
        held, after = _pull(vm, 'Counter', edge, dx, dy)
        check_eq(held, want, "geometry while dragging edge %r outwards" % edge)
        check_eq(after, want, "geometry after dragging edge %r outwards" % edge)
        held, after = _pull(vm, 'Counter', edge, -dx, -dy)
        check_eq(after, (x, y, cw, ch), "geometry after dragging edge %r back" % edge)


def test_resize_stops_at_the_minimum_size_and_the_screen(vm):
    vm.out('settings set dock.hide 2')              # the limits of the screen, without the dock's strip
    _fresh_counter(vm)
    sw, sh = vm.screen
    bar = vm.wininfo()[1]['bar']
    _place(vm, 'Counter', 200, 120)
    w = vm.window('Counter')
    x, y, top, right, bottom = w.x, w.y, w.top, w.x + w.w, w.y + w.top + w.h
    _, after = _pull(vm, 'Counter', 'rb', -500, -500)
    check_eq(after, (x, y, 240, 160), "below the minimum, by the bottom right corner")
    _, after = _pull(vm, 'Counter', 'rb', right - (x + 240), bottom - (y + top + 160))
    _, after = _pull(vm, 'Counter', 'lt', 500, 500)
    check_eq(after, (right - 240, bottom - top - 160, 240, 160), "below the minimum, by the top left corner")
    _place(vm, 'Counter', 200, 120)
    for edge, dx, dy in (('l', -900, 0), ('t', 0, -700), ('r', 900, 0), ('b', 0, 700)):
        _pull(vm, 'Counter', edge, dx, dy)
    w = vm.window('Counter')
    check_eq((w.x, w.y, w.x + w.w, w.y + w.top + w.h), (0, bar, sw, sh), "every edge dragged past the screen")
    vm.out('settings set dock.hide 1')


def test_fixed_and_maximized_windows_do_not_resize(vm):
    if vm.window('Counter') is not None:            # a press beside the fixed window must reach nothing else
        vm.close_window(vm.window('Counter'))
        vm.wait_no_window(title='Counter')
    vm.sh('gtest &')
    g = vm.wait_window('Hello, MeoOS')
    for edge in ('r', 'b', 'rb'):
        before = (g.x, g.y, g.w, g.h)
        _, after = _pull(vm, g.title, edge, 40, 30)
        check_eq(after, before, "a window that cannot be resized, edge %r" % edge)
    vm.close_window(vm.window(g.title))
    _fresh_counter(vm)
    vm.click(*vm.window('Counter').maximize)
    time.sleep(0.4)
    w = vm.window('Counter')
    check(w.maximized, "Counter did not maximize")
    edge = (w.x + w.w - 2, w.y + w.top + w.h // 2)
    vm.drag(edge[0], edge[1], edge[0] - 100, edge[1])
    after = vm.window('Counter')
    check_eq((after.w, after.h), (w.w, w.h), "a maximized window was resized")
    _fresh_counter(vm)


# The design team's resize pointers: '#' black, 'o' white, '.' clear
def _art(shape):
    """The pointer picture of a shape, read from the generated gui/cursor_art.c: its opaque pixels, from the hot spot."""
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'gui', 'cursor_art.c')) as f:
        src = f.read()
    w, hx, hy, name = re.search(r'\[WIN_CURSOR_%s\] = \{ (\d+), \d+, (\d+), (\d+), \d+, (\w+) \}' % shape, src).groups()
    data = re.search(r'%s\[\] = \{(.*?)\};' % name, src, re.S).group(1)
    art = {}
    for i, p in enumerate(int(v, 0) for v in data.split(',') if v.strip()):
        if p >> 24 == 0xFF:
            art[(i % int(w) - int(hx), i // int(w) - int(hy))] = (p >> 16 & 255, p >> 8 & 255, p & 255)
    return art


def _shows(img, art, x, y):
    """Is the pointer 'art' on the screen, pointing at (x, y)? Pixels beyond the screen's edge are not looked at."""
    return all(img.px(x + i, y + j) == c for (i, j), c in art.items() if 0 <= x + i < img.w and 0 <= y + j < img.h)


def test_resize_pointers(vm):
    _fresh_counter(vm)
    _place(vm, 'Counter', 200, 120)
    shapes = {'l': 'RESIZE_EW', 'r': 'RESIZE_EW', 't': 'RESIZE_NS', 'b': 'RESIZE_NS',
              'lt': 'RESIZE_NWSE', 'rb': 'RESIZE_NWSE', 'rt': 'RESIZE_NESW', 'lb': 'RESIZE_NESW'}
    shapes = {edge: _art(name) for edge, name in shapes.items()}
    w = vm.window('Counter')
    around = (w.x - 30, w.y - 30, w.w + 60, w.top + w.h + 60)
    park = (750, 560)
    _tablet(vm, *park)
    time.sleep(0.5)
    clean = vm.screendump().crop_bytes(*around)         # the window and its grab areas, no pointer near
    for edge, art in shapes.items():
        x, y = _grip(vm.window('Counter'), edge)
        _tablet(vm, x, y)
        time.sleep(0.3)
        img = vm.screendump()
        img.save_png(os.path.join(vm.outdir, 'pointer-%s.png' % edge))
        check(_shows(img, art, x, y), "no resize pointer on edge %r" % edge)
        vm.button(True)                             # it stays for the whole drag, also away from the edge
        _tablet(vm, x + 1, y + 1)
        _tablet(vm, 700, 500)
        time.sleep(0.4)
        check(_shows(vm.screendump(), art, 700, 500), "the pointer changed during a drag of edge %r" % edge)
        _tablet(vm, x, y)
        time.sleep(0.4)
        vm.button(False)
        time.sleep(0.3)
        _tablet(vm, *park)
        time.sleep(0.5)
        check(vm.screendump().crop_bytes(*around) == clean, "the pointer left a trail after edge %r" % edge)
    w = vm.window('Counter')
    _tablet(vm, w.x + w.w + 60, w.y + 60)
    time.sleep(0.3)
    img = vm.screendump()
    img.save_png(os.path.join(vm.outdir, 'pointer-arrow.png'))
    check(not _shows(img, _art('RESIZE_EW'), w.x + w.w + 60, w.y + 63), "still a resize pointer away from the window")
    _fresh_counter(vm)


def _red(img, x, y):
    return img.px(x, y) == (255, 0, 0)


def test_resize_shows_only_complete_frames(vm):
    """While an app takes its time to redraw at a new size, the window keeps showing what it last drew."""
    for w in vm.windows():
        vm.close_window(w)
    vm.sh('gtest slow 250 &')
    w = vm.wait_window('slow')
    time.sleep(0.8)
    _place(vm, 'slow', 150, 120)
    w = vm.window('slow')
    inside = [(w.x + 20, w.y + w.top + 20), (w.x + w.w // 2, w.y + w.top + w.h // 2), (w.x + w.w - 30, w.y + w.top + w.h - 30)]
    check(all(_red(vm.screendump(), *p) for p in inside), "the window is not red to begin with")
    x, y = _grip(w, 'rb')
    _tablet(vm, x, y)
    vm.button(True)
    bad = frames = 0
    for step in range(1, 9):                        # a drag, with a picture after every step
        _tablet(vm, x + step * 12, y + step * 9)
        for _ in range(3):
            img = vm.screendump()
            frames += 1
            bad += not all(_red(img, *p) for p in inside)
    vm.button(False)
    time.sleep(1.5)
    vm.note("%d pictures during the drag, %d with the content missing" % (frames, bad))
    check_eq(bad, 0, "pictures with the content missing")
    w = vm.window('slow')
    check_eq((w.w, w.h), (396, 272), "size after the drag")
    check(_red(vm.screendump(), w.x + w.w - 10, w.y + w.top + w.h - 10), "the new frame never came")
    vm.close_window(w)


def test_resize_does_not_wait_for_a_hung_app(vm):
    for w in vm.windows():
        vm.close_window(w)
    vm.sh('gtest slow 60000 &')
    w = vm.wait_window('slow')
    time.sleep(0.8)
    x, y = _grip(w, 'r')
    _tablet(vm, x, y)
    vm.button(True)
    _tablet(vm, x + 60, y)
    time.sleep(1.2)                                 # longer than the server waits for a frame
    _tablet(vm, x + 100, y)
    vm.button(False)
    time.sleep(1.2)
    now = vm.window('slow')
    check_eq(now.w, w.w + 100, "the window did not follow the drag")
    img = vm.screendump()
    check(_red(img, now.x + 20, now.y + now.top + 20), "the old content is gone")
    check(not _red(img, now.x + now.w - 10, now.y + now.top + 20), "the grown part is not the background")
    vm.sh('kill %d' % now.pid)
    vm.wait_no_window(title='slow')
    vm.launch('counter', 'Counter')


def test_mouse_leave(vm):
    """gtest leave: one WIN_EV_MOUSE_LEAVE per leave, in every way a pointer can leave (gui/app_gtest.c)."""
    for w in vm.windows():
        vm.close_window(w)
    try:
        # only the signed-in user's programs may inject input, and the console's root may not be that user;
        # su has no -c, so become that user in the serial shell and leave again
        mark = vm.mark()
        vm.send('su %s\r' % vm.desktop_user)
        vm.expect(r'[#$] ', 10, mark=mark, what="the shell of the desktop's user")
        try:
            out = vm.sh('gtest leave', 60)[1]
        finally:
            mark = vm.mark()
            vm.send('exit\r')
            vm.expect(r'# ', 10, mark=mark, what="root's shell again")
        check('leave: all ok' in out and 'FAILED' not in out, out)
        check(out.count(': ok') >= 16, out)
    finally:
        vm.reboot()                                 # the test leaves the screen locked: start afresh
        vm.launch('counter', 'Counter')


def test_drag_window_by_title_bar(vm):
    w = vm.window('Counter')
    gx, gy = w.grip
    vm.drag(gx, gy, gx + 120, gy + 80)
    w2 = vm.window('Counter')
    check_eq((w2.x - w.x, w2.y - w.y), (120, 80), "window movement")
    # a window cannot be dragged under the bar or completely off the screen
    gx, gy = w2.grip
    vm.drag(gx, gy, gx, 2)
    w3 = vm.window('Counter')
    check(w3.y >= vm.wininfo()[1]['bar'], "the window went under the top bar (y=%d)" % w3.y)
    gx, gy = w3.grip
    vm.drag(gx, gy, 799, 599)
    w4 = vm.window('Counter')
    check(w4.x < 800 and w4.y < 600, "the window left the screen: %r" % w4)
    vm.drag(min(w4.maximize[0] + 25, 798), w4.close[1], 300, 200)      # the visible part right of the buttons
    check(vm.window('Counter').x < 400, "a window at the screen edge cannot be dragged back")


def test_minimize_and_restore(vm):
    w = vm.window('Counter')
    vm.move(700, 500)                               # no pointer and no hover effect in the picture
    time.sleep(0.4)
    shown = vm.screendump().crop_bytes(w.x, w.y, w.w, w.h + w.top)
    vm.click(*w.minimize)
    vm.move(700, 500)                               # the pointer out of the picture
    w0 = w
    w = wait_for(lambda: (lambda x: x if x.minimized else None)(vm.window('Counter')), 3, what="the window to be minimized")
    wait_for(lambda: vm.screendump().crop_bytes(w0.x, w0.y, w0.w, w0.h + w0.top) != shown, 3, what="the minimized window to leave the screen")
    chip = [c for c in vm.wininfo()[1]['chips'] if c[0] == w.id]
    check(chip, "a minimized window has no chip in the bar")
    vm.click(*chip[0][1])
    w = wait_for(lambda: (lambda x: x if not x.minimized else None)(vm.window('Counter')), 3, what="the window to come back")
    check(w.focus, "a restored window should have the focus")
    vm.move(700, 500)
    wait_for(lambda: vm.screendump().crop_bytes(w0.x, w0.y, w0.w, w0.h + w0.top) == shown, 3, what="the restored window to be drawn as before")


def test_maximize_and_restore(vm):
    w = vm.window('Counter')
    vm.click(*w.maximize)
    m = wait_for(lambda: (lambda x: x if x.maximized else None)(vm.window('Counter')), 3, what="the window to be maximized")
    _, info = vm.wininfo()
    check_eq((m.x, m.y, m.w), (0, info['bar'], vm.screen[0]), "position and width of a maximized window")
    check_eq(m.y + m.top + m.h, vm.screen[1], "a maximized window should reach the bottom of the screen")
    check(vm.wait_text('Count by ten', m), "the app did not redraw in the new size")
    vm.click_text('+', m)                           # input still lands on the right widget
    check(vm.wait_text('1', m), "a click in a maximized window missed its button")
    vm.click_text('Reset', m)
    vm.click(*m.maximize)
    r = wait_for(lambda: (lambda x: x if not x.maximized else None)(vm.window('Counter')), 3, what="the window to be restored")
    check_eq((r.x, r.y, r.w, r.h), (w.x, w.y, w.w, w.h), "geometry after restoring")


def test_focus_follows_click(vm):
    a = vm.window('Counter')
    b = vm.launch('hellogui', 'Hello')
    check(vm.window('Hello').focus and not vm.window('Counter').focus, "the new window did not take the focus")
    a = vm.window('Counter')
    b = vm.window('Hello')
    # click a part of Counter that Hello does not cover
    pts = [(a.x + dx, a.y + a.top + dy) for dx in (6, a.w - 6) for dy in (6, a.h - 6)]
    free = [p for p in pts if not (b.x <= p[0] < b.x + b.w and b.y <= p[1] < b.y + b.h + b.top)]
    check(free, "test setup: Hello covers Counter completely")
    vm.click(*free[0])
    a = vm.window('Counter')
    check(a.focus, "a click in a window did not focus it")
    check_eq(a.z, len(vm.windows()) - 1, "the clicked window should be on top")


def test_keyboard_goes_to_the_focused_window(vm):
    w = vm.window('Hello')
    vm.click(*w.grip)                    # focus it by its title bar
    t = vm.wait_text('MeoOS', w)                     # the name field
    vm.click(*t.center)
    vm.key('ctrl', 'a')
    vm.type('Tester 42')
    check(vm.wait_text('Tester 42', w), "typed text did not arrive in the input")
    vm.click_text('Say hello', w)
    check(vm.wait_text('Hello, Tester 42!', w), "the greeting did not appear")
    # editing keys
    vm.click(*vm.wait_text('Tester 42', w).center)
    vm.key('end'); vm.key('backspace'); vm.key('backspace'); vm.key('backspace')
    vm.type('!')
    check(vm.wait_text('Tester!', w), "backspace/end did not edit the input")
    vm.key('ret')
    check(vm.wait_text('Hello, Tester!!', w), "Enter in the input did not submit")


def test_shift_and_symbols(vm):
    w = vm.window('Hello')
    vm.click(*vm.wait_text('Tester!', w).center)
    vm.key('ctrl', 'a')
    vm.type('A_b-C/1+2=3?')
    check(vm.wait_text('A_b-C/1+2=3?', w), "shifted keys and symbols are not typed correctly")


def test_clipboard_between_windows(vm):
    w = vm.window('Hello')
    vm.click(*vm.wait_text('A_b-C/1+2=3?', w).center)
    vm.key('ctrl', 'a'); vm.key('ctrl', 'c')
    vm.key('ctrl', 'a'); vm.type('x')
    check(vm.wait_text('x', w), "typing over a selection")
    vm.key('ctrl', 'a'); vm.key('ctrl', 'v')
    check(vm.wait_text('A_b-C/1+2=3?', w), "copy and paste did not bring the text back")


def test_close_button(vm):
    for title in ('Hello', 'Counter'):
        w = vm.window(title)
        vm.close_window(w)
        wait_for(lambda: vm.ended(w.pid), 5, what="the task of %s to end" % title)
    check_eq(vm.windows(), [], "windows after closing all")


def test_close_button_asks_a_responsive_app_every_time(vm):
    """An app that answers the close request (here: with a question to the user) is never force-closed, however
    often and however slowly the close button is clicked. The force-close of the next test must not trigger."""
    vm.out('echo keep > /root/closeask.txt')
    w = vm.launch('editor /root/closeask.txt', 'closeask.txt')
    vm.click(*vm.wait_text('keep', w).center)
    vm.type('zz')                                           # unsaved changes: closing asks first
    for pause in (0.2, 2.6, 2.6):
        vm.click(*vm.window(pid=w.pid).close)
        check(vm.wait_text('Save changes to ', w, exact=False), "closing with unsaved changes did not ask")
        vm.key('esc')                                       # cancel: the window stays
        time.sleep(pause)
        check(vm.window(pid=w.pid) is not None, "the window of a responsive app was force-closed")
    vm.click(*vm.window(pid=w.pid).close)
    vm.wait_text('Save changes to ', w, exact=False)
    vm.click_text('Discard', w)
    vm.wait_no_window(pid=w.pid)
    wait_for(lambda: vm.ended(w.pid), 5, what="Editor to end")
    check_eq(vm.out('cat /root/closeask.txt'), 'keep\n', "Discard must not write the file")


test_close_button_asks_a_responsive_app_every_time.timeout = 90


def test_hung_app_can_be_force_closed(vm):
    """An app that no longer reads its events: the first click on close only asks; a second click more than
    2 seconds later, with the request still unread, removes the window."""
    w = vm.launch('guihang', 'Hung')
    vm.click(*w.close)
    time.sleep(0.5)
    vm.click(*w.close)                                      # too early: still only a request
    time.sleep(0.5)
    check(vm.window(pid=w.pid) is not None, "the window was removed before the 2 s timeout")
    time.sleep(2.2)
    check(vm.window(pid=w.pid) is not None, "the window was removed without a second click")
    vm.click(*w.close)
    vm.wait_no_window(pid=w.pid, timeout=3)
    img = vm.screendump()
    check(vm.find_text('This app does not answer') is None, "the removed window is still painted")


def test_force_closed_app_does_not_keep_running(vm):
    """After its window was force-closed, the hung app has nothing left to show: its task should be ended too,
    not left running without a window."""
    hung = [p for p, n in vm.tasks().items() if n == 'guihang']
    for p in hung:
        vm.sh('kill %d' % p)
    check(not hung, "the window of the hung app is gone but its task (pid %s) kept running" % hung)




def test_window_of_a_killed_app_disappears(vm):
    w = vm.launch('counter', 'Counter')
    vm.sh('kill %d' % w.pid, ok=True)
    vm.wait_no_window('Counter')
    img = vm.screendump()
    check(img.colors(w.x, w.y, w.w, w.h, step=8) < 200 and vm.find_text('Count by ten') is None, "the dead window is still painted")


def test_c_api_window(vm):
    w = vm.launch('gtest', 'Hello, MeoOS')
    m = vm.mark()
    vm.click(w.x + 50, w.y + w.top + 60)
    vm.expect(r'click 50,60 \(1\)', 5, mark=m, what="the click reported by gtest with window-relative coordinates")
    vm.close_window(w)


def test_window_churn_leaves_the_heap_alone(vm):
    out = vm.out('guistress 150', timeout=40)
    m = re.search(r'heap used before (\d+) after (\d+)', out)
    check(m, "guistress output: %r" % out)
    grown = int(m.group(2)) - int(m.group(1))
    check(abs(grown) < 4096, "150 window create/destroy rounds changed the heap by %d bytes" % grown)


def test_several_windows(vm):
    for i in range(8):
        vm.sh('counter &', ok=True)
    wait_for(lambda: len(vm.windows()) == 8, 10, what="8 windows")
    zs = sorted(w.z for w in vm.windows())
    check_eq(zs, list(range(8)), "stacking order")
    vm.close_all_windows()
    wait_for(lambda: 'counter' not in vm.tasks().values(), 8, what="all counter tasks to end")


def test_windows_are_not_a_fixed_number(vm):
    """There is no window limit but memory (docs/graphics/gui.md, "How many windows"): more apps than the old table of 12
    had room for all get a window, keep working, and all of them go again."""
    for i in range(20):
        vm.sh('counter &', ok=True)
        wait_for(lambda: len(vm.windows()) == i + 1, 10, what="window %d" % (i + 1))
    w = vm.windows()[-1]
    vm.click_text('+', w)
    check(vm.wait_text('1', w), "an app does not take clicks among 20 windows")
    for p, name in vm.tasks().items():
        if name == 'counter':
            vm.sh('kill %d' % p)
    wait_for(lambda: 'counter' not in vm.tasks().values() and not vm.windows(), 10, what="every app and window to be gone")


test_windows_are_not_a_fixed_number.timeout = 120


def test_power_menu(vm):
    _, info = vm.wininfo()
    vm.open_power_menu()
    labels = {t.s for t in vm.texts()}
    check('Restart' in labels and 'Shut down' in labels, "power menu items: %s" % sorted(labels))
    vm.click(300, 400)
    check_eq(vm.wininfo()[1]['popup'], POPUP_NONE, "popup after a click outside")


def test_restart_from_the_power_menu(vm):
    vm.out('echo before-restart > /root/gui-restart.txt')
    m = vm.mark()
    vm.open_power_menu()
    t = vm.wait_text('Restart')
    vm.click(*t.center)
    vm.expect(r'meoos login: ', 40, mark=m, what="the login prompt after Restart")
    vm.login()
    check_eq(vm.out('cat /root/gui-restart.txt'), 'before-restart\n', "file written just before a GUI restart")
