"""The camera: the core, the fake camera and the Camera app (docs/apps/camera-design.md). The image needs the fake
camera: CAMERA_FAKE=1 tests/run.sh camera (with a BUILD directory of its own); without it the tests are
skipped. Screenshots for the design check are saved in the output directory (C3_KEEP=1)."""
import time
from c3test import *

CAMERA = 0                                      # the kind of the privacy sign
FOLDER = '/root/Pictures/Camera'
FPS = '30 fps'                                  # the status bar of a running preview
TITLE_H = 26                                    # a window's title bar, above its content
STRIP_FROM_BOTTOM = 43                          # middle of the capture strip, above the content's bottom edge
WIDTH = 580                                     # of the window as it opens
THUMB = (42, 24)                                # the thumbnail's button with its border: a photo of 1280 x 720


def _need_fake(vm):
    vm.need_hooks()
    if vm.sh('which camfake')[0]:
        raise Skip("needs the fake camera of a CAMERA_FAKE=1 build")


def _signed(vm):
    return CAMERA in [k for k, _, _ in vm.wininfo()[1]['signs']]


def _photos(vm):
    status, out = vm.sh('ls %s' % FOLDER)
    return out.split() if status == 0 else []        # no folder before the first photo


def _window(vm):
    return [w for w in vm.windows() if w.title == 'Camera']


def _strip_y(w):
    return w.y + TITLE_H + w.h - STRIP_FROM_BOTTOM


def test_no_camera(vm):
    _need_fake(vm)
    vm.launch('camera', title='Camera')
    vm.wait_text('No camera')
    check(not _signed(vm), "no camera sign without a camera")
    vm.screendump('camera-none')


def test_a_camera_that_appears_is_shown(vm):
    _need_fake(vm)
    vm.out('camfake plug')
    vm.wait_text(FPS, timeout=8)
    vm.wait_text('Fake Camera')
    vm.wait_text('640 x 480')
    wait_for(lambda: _signed(vm), 4, what="the camera sign")
    time.sleep(1.0)
    w = _window(vm)[0]
    first = vm.screendump('camera-live-dark')
    time.sleep(0.5)
    second = vm.screendump()
    middle = (w.x + 40, w.y + 80, w.w - 80, w.h - 180)
    check(first.crop_bytes(*middle) != second.crop_bytes(*middle), "the preview moves")
    check(second.colors(*middle) >= 8, "the preview shows the colored bars")
    vm.out('settings set ui.dark 0')
    time.sleep(1.5)
    vm.screendump('camera-live-light')
    vm.out('settings set ui.dark 1')


def test_space_takes_a_photo_at_the_best_mode(vm):
    _need_fake(vm)
    before = _photos(vm)
    vm.key('spc')
    wait_for(lambda: len(_photos(vm)) == len(before) + 1, 10, what="a new photo")
    name = sorted(set(_photos(vm)) - set(before))[0]
    check(name.startswith('IMG_') and name.endswith('.jpg'), "the photo's name: %s" % name)
    vm.wait_text(FPS, timeout=8)            # back to the preview mode
    time.sleep(0.5)
    vm.screendump('camera-photo-dark')          # with the thumbnail
    vm.key('ret')
    wait_for(lambda: len(_photos(vm)) == len(before) + 2, 10, what="a second photo, with Enter")


def test_the_thumbnail_opens_photos(vm):
    _need_fake(vm)
    w = _window(vm)[0]
    vm.click(w.x + 30, _strip_y(w))             # the thumbnail, at the left of the strip
    wait_for(lambda: any('.jpg' in x.title or x.title == 'Photos' for x in vm.windows()), 10, what="Photos")
    for x in vm.windows():
        if x.title != 'Camera':
            vm.sh('kill %d' % x.pid)
    wait_for(lambda: len(vm.windows()) == 1, 6, what="only Camera to be left")


def _px(v, percent):
    return (v * percent + 50) // 100


def _strip_left(vm, w, percent, name=None):
    """What the capture strip shows at its left: the thumbnail and what is around it, in real pixels. The size of
    the thumbnail's button is `THUMB`."""
    img = vm.screendump(name)
    x, y = w.x + 2, w.y + w.top + w.h - _px(STRIP_FROM_BOTTOM + 20, percent)
    return [[img.px(x + i, y + j) for i in range(_px(60, percent))] for j in range(_px(40, percent))]


def _resize_interface(vm, percent):
    """Another interface size with Camera open. Skips when the screen is too small for it."""
    vm.out('settings set ui.scale %d' % percent)
    wait_for(lambda: abs(_window(vm)[0].w - _px(WIDTH, percent)) <= 2, 6, what="Camera at %d %%" % percent)
    time.sleep(1.5)
    return _window(vm)[0]


def _check_ring(vm, w, percent):
    """Tab to the thumbnail: the focus ring is all around it, over the picture. The camera must stand still."""
    vm.move(3, vm.screen[1] // 2)
    time.sleep(0.6)
    before = _strip_left(vm, w, percent)
    for _ in range(4):                          # camera, size, Mirror, the thumbnail
        vm.key('tab')
    time.sleep(0.8)
    after = _strip_left(vm, w, percent, 'camera-ring-%d' % percent)
    vm.key('tab')                               # to the shutter, whose ring is elsewhere
    time.sleep(0.8)
    away = _strip_left(vm, w, percent)
    cells = [(i, j) for j, line in enumerate(after) for i, c in enumerate(line) if c != away[j][i]]
    check(cells, "a focus ring on the thumbnail at %d %%" % percent)
    colors = [after[j][i] for i, j in cells]
    ring = max(set(colors), key=colors.count)
    ring_cells = [(i, j) for i, j in cells if after[j][i] == ring]
    x0, x1 = min(i for i, _ in ring_cells), max(i for i, _ in ring_cells)
    y0, y1 = min(j for _, j in ring_cells), max(j for _, j in ring_cells)
    size = (x1 - x0 + 1, y1 - y0 + 1)
    want = (_px(THUMB[0] - 2, percent), _px(THUMB[1] - 2, percent))
    check(abs(size[0] - want[0]) <= 1 and abs(size[1] - want[1]) <= 1, "the ring is %s, wanted %s" % (size, want))
    middle_x, middle_y = (x0 + x1) // 2, (y0 + y1) // 2
    for i, j in ((x0, middle_y), (x1, middle_y), (middle_x, y0), (middle_x, y1)):
        check_eq(after[j][i], ring, "the ring's color at %d, %d, %d %%" % (i, j, percent))
    check(after[middle_y][middle_x] == before[middle_y][middle_x], "the picture inside the ring")


def test_the_thumbnail_shows_the_focus_ring(vm):
    """At 100 % and at 90 %, a size that every screen has room for."""
    _need_fake(vm)
    vm.out('camfake stall')
    try:
        _check_ring(vm, _window(vm)[0], 100)
        w = _resize_interface(vm, 90)
        _check_ring(vm, w, 90)
    finally:
        vm.out('settings set ui.scale 100')
        vm.out('camfake resume')
    vm.wait_text(FPS, timeout=8)


def test_another_interface_size_is_drawn_sharp(vm):
    """The preview takes each real pixel from the camera's picture: a line of the colored bars has their colors and
    none between them. A stretched window blends them. The thumbnail goes when the photos are gone."""
    _need_fake(vm)
    vm.out('camfake stall')
    try:
        w = _resize_interface(vm, 90)
        img = vm.screendump('camera-90')
        y = w.y + w.top + w.h // 4
        seen = {img.px(x, y) for x in range(w.x + 2, w.x + w.w - 2)}
        check(8 <= len(seen) <= 10, "%d colors in a line of the bars" % len(seen))
        check(len({c for line in _strip_left(vm, w, 90) for c in line}) > 4, "the thumbnail at 90 %")
        vm.out('rm -r %s' % FOLDER)
        w = _resize_interface(vm, 100)
        flat = {c for line in _strip_left(vm, w, 100) for c in line}
        check_eq(len(flat), 1, "colors where the thumbnail was")
    finally:
        vm.out('settings set ui.scale 100')
        vm.out('camfake resume')
    vm.wait_text(FPS, timeout=8)


def test_opening_it_again_makes_no_second_window(vm):
    """As the signed-in user, as a terminal of the desktop does it: only that user's windows are listed."""
    _need_fake(vm)
    vm.sh('kill %d' % _window(vm)[0].pid)
    wait_for(lambda: not _window(vm), 6, what="the window to close")
    vm.send('su %s\r' % vm.desktop_user)
    time.sleep(1.0)
    vm.launch('camera', title='Camera')
    vm.wait_text(FPS, timeout=8)
    vm.sh('camera &')
    time.sleep(3.0)
    check_eq(len(_window(vm)), 1, "Camera windows")
    vm.send('exit\r')
    time.sleep(1.0)


def test_a_camera_held_by_another_program_is_in_use(vm):
    _need_fake(vm)
    vm.sh('kill %d' % _window(vm)[0].pid)
    wait_for(lambda: not _window(vm), 6, what="the window to close")
    vm.out('camfake hold')
    vm.launch('camera', title='Camera')
    vm.wait_text('In use by Recorder')
    vm.screendump('camera-in-use')
    vm.out('camfake release')
    vm.wait_text(FPS, timeout=8)
    w = _window(vm)[0]
    vm.click(w.x + w.w - 34, w.y + TITLE_H + 14)    # Mirror, at the right of the toolbar
    time.sleep(1.0)
    vm.screendump('camera-mirror')
    vm.click(w.x + w.w - 34, w.y + TITLE_H + 14)


def test_unplug_and_replug_while_streaming(vm):
    _need_fake(vm)
    vm.out('camfake unplug')
    vm.wait_text('No camera', timeout=8)
    wait_for(lambda: not _signed(vm), 6, what="the camera sign to go")
    vm.out('camfake plug')
    vm.wait_text(FPS, timeout=8)


def test_a_stalled_camera_gives_no_photo(vm):
    _need_fake(vm)
    before = _photos(vm)
    vm.out('camfake stall')
    time.sleep(0.5)
    w = _window(vm)[0]
    vm.click(w.x + w.w // 2, _strip_y(w))       # the shutter
    vm.wait_text('No frame from the camera', timeout=10)
    check_eq(_photos(vm), before, "no file")
    vm.out('camfake resume')
    vm.wait_text(FPS, timeout=8)


def test_closing_gives_the_camera_back(vm):
    _need_fake(vm)
    vm.sh('kill %d' % _window(vm)[0].pid)
    wait_for(lambda: not _signed(vm), 6, what="the camera sign to go")
    vm.launch('camera', title='Camera')
    vm.wait_text(FPS, timeout=8)
    vm.sh('kill %d' % _window(vm)[0].pid)
    vm.out('camfake unplug')


def test_locking_stops_the_stream(vm):
    """Last: the screen stays locked (the account of the tests has no password to unlock with)."""
    _need_fake(vm)
    vm.out('camfake plug')
    vm.launch('camera', title='Camera')
    wait_for(lambda: _signed(vm), 8, what="the camera sign")
    vm.out('session lock')
    wait_for(lambda: not _signed(vm), 6, what="the camera sign to go at lock")


for _test in (test_space_takes_a_photo_at_the_best_mode, test_closing_gives_the_camera_back,
              test_the_thumbnail_shows_the_focus_ring, test_another_interface_size_is_drawn_sharp):
    _test.timeout = 120
