"""Photos as a signed-in user meets it: started without a file it asks with the shared chooser; a picture opens
from Files and from the desktop (a song opens in Music); its menu makes it the wallpaper."""
import base64
import struct
import time
import zlib

from c3test import *


def _picture(w, h):
    """A PNG with a sky, a sun and two hills, so that a screenshot shows which way it lies."""
    rows = []
    for y in range(h):
        row = bytearray()
        for x in range(w):
            colour = (130, 180, 220)
            if (x - 3 * w // 4) ** 2 + (y - h // 4) ** 2 < (h // 9) ** 2:
                colour = (245, 200, 80)
            if y > h // 2 + abs(x - w // 3) // 2:
                colour = (80, 130, 90)
            if y > 2 * h // 3 + abs(x - 3 * w // 4) // 4:
                colour = (50, 90, 70)
            row += bytes(colour)
        rows.append(b'\0' + bytes(row))

    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(b''.join(rows), 9)) + chunk(b'IEND', b''))


def _exif():
    """An EXIF block with what a camera writes about a shot, position included."""
    def entry(tag, kind, value, count=None):
        return (tag, kind, len(value) if count is None else count, value)

    def text(tag, s):
        return entry(tag, 2, s.encode() + b'\0')

    def fractions(tag, *values):
        return entry(tag, 5, b''.join(struct.pack('>II', n, d) for n, d in values), len(values))

    sub = [text(0x9003, '2026:08:14 17:42:05'), fractions(0x829A, (1, 250)), fractions(0x829D, (8, 1)),
           entry(0x8827, 3, struct.pack('>H', 160), 1), fractions(0x920A, (35, 1)),
           text(0xA434, 'Example 35mm f/2 lens with a long name')]
    gps = [text(1, 'N'), fractions(2, (46, 1), (21, 1), (4896, 100)), text(3, 'E'),
           fractions(4, (14, 1), (5, 1), (3768, 100))]
    def first(sub_at, gps_at):
        return [text(0x010F, 'Example'), text(0x0110, 'Camera One'),
                entry(0x8769, 4, struct.pack('>I', sub_at), 1), entry(0x8825, 4, struct.pack('>I', gps_at), 1)]
    sizes = [2 + 12 * len(d) + 4 for d in (first(0, 0), sub, gps)]
    heap, heap_at, out = b'', 8 + sum(sizes), b'MM\0*\0\0\0\x08'
    for directory in (first(8 + sizes[0], 8 + sizes[0] + sizes[1]), sub, gps):
        out += struct.pack('>H', len(directory))
        for tag, kind, count, value in directory:
            out += struct.pack('>HHI', tag, kind, count)
            if len(value) <= 4:
                out += value.ljust(4, b'\0')
            else:
                out += struct.pack('>I', heap_at + len(heap))
                heap += value
        out += b'\0' * 4
    return out + heap


def _with_exif(png):
    block = _exif()
    chunk = struct.pack('>I', len(block)) + b'eXIf' + block + struct.pack('>I', zlib.crc32(b'eXIf' + block))
    return png[:33] + chunk + png[33:]                  # after the signature and the header chunk


def _setup(vm):
    """The pictures in Pictures and on the desktop of whoever is signed in. Returns that home folder."""
    time.sleep(3)
    vm.sign_in()
    user = vm.desktop_user
    home = '/root' if user == 'root' else '/home/' + user
    vm.sh('mkdir -p %s/Pictures %s/Desktop' % (home, home), ok=True)
    plain = _picture(640, 400)
    for data, targets in ((plain, ('Pictures/hills.png', 'Pictures/lake.png', 'Desktop/view.png')),
                          (_with_exif(plain), ('Pictures/camera.png',))):
        data = base64.b64encode(data).decode()
        vm.sh('rm -f /tmp/p.b64', ok=True)
        for i in range(0, len(data), 160):
            vm.sh('echo %s >> /tmp/p.b64' % data[i:i + 160], ok=True)
        for target in targets:
            vm.sh('base64 -d /tmp/p.b64 > %s/%s' % (home, target), ok=True)
    vm.sh('chown -R %s %s' % (user, home), ok=True)
    # the harness signs in without what a session starts; the desktop is one of those, so sign in again
    vm.sh('session logout', ok=True)
    time.sleep(2)
    vm.sh('session login %s' % user, ok=True)
    vm.wait_text('view.png', timeout=30)
    return home


def _start_menu(vm):
    vm.click(*vm.wininfo()[1]['start'])
    vm.click_text('Photos')
    return vm.wait_window('Photos', timeout=60)


def _shots(vm, name):
    """The screen in both themes, dark last so that the light one stays set."""
    for theme, dark in (('dark', 1), ('light', 0)):
        vm.out('settings set ui.dark %d' % dark)
        time.sleep(1.5)
        vm.screendump('photos-%s-%s' % (name, theme))


def test_open_asks_with_the_shared_chooser(vm):
    _setup(vm)
    w = _start_menu(vm)
    vm.click_text('Open...', w)
    c = vm.wait_window('Open', timeout=30)
    check('filechooser' in vm.out('ps'), "the chooser is not the shared program")
    vm.wait_text('Cancel', c, timeout=15)
    time.sleep(.5)                                  # a dialog takes no press for a moment after it opens
    vm.click_text('Cancel', c)
    vm.wait_no_window('Open')
    vm.click_text('Open...', vm.window(pid=w.pid))
    c = vm.wait_window('Open', timeout=30)
    vm.wait_text('Cancel', c, timeout=15)
    time.sleep(.5)
    vm.click_text('Pictures', c, nth=0)
    vm.wait_text('hills.png', c)
    _shots(vm, 'open')
    vm.click_text('hills.png', vm.window(pid=c.pid), double=True)
    shown = vm.wait_window('hills.png', timeout=30)
    vm.wait_text('640 x 400', shown, exact=False, timeout=15)
    _shots(vm, 'view')


def test_menu_sets_the_wallpaper(vm):
    w = vm.wait_window('hills.png')
    check_eq(vm.sh('test -f %s/.wallpaper' % ('/root' if vm.desktop_user == 'root' else '/home/' + vm.desktop_user))[0],
             1, "a picture of the user's own before one was chosen")
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2, button='right')
    vm.wait_text('Set as wallpaper', timeout=10)
    _shots(vm, 'view-menu')
    vm.click_text('Set as wallpaper')
    home = '/root' if vm.desktop_user == 'root' else '/home/' + vm.desktop_user
    wait_for(lambda: vm.sh('cmp %s/.wallpaper %s/Pictures/hills.png' % (home, home))[0] == 0, 15,
             what="the copy that is the wallpaper")
    vm.close_window(w)
    time.sleep(2)
    _shots(vm, 'wallpaper')


def test_files_and_desktop_open_pictures_in_photos(vm):
    # by double click, by Enter and by the menu; Editor would title its window the same, so ask who runs
    for way in ('double', 'enter', 'menu'):
        if way == 'double':
            vm.click_text('view.png', double=True)
        else:
            vm.click(*vm.wait_text('view.png').center, button='right' if way == 'menu' else 'left')
            if way == 'menu':
                vm.click_text('Open')
            else:
                vm.key('ret')
        w = vm.wait_window('view.png', timeout=60)
        program = [line.split()[-1] for line in vm.out('ps').splitlines() if line.split()[:1] == [str(w.pid)]]
        check_eq(program, ['photos'], "the program that shows a picture opened from the desktop (%s)" % way)
        vm.close_window(w)
        time.sleep(1)
    # a song opens in Music, and no Editor shows it as text
    home = '/root' if vm.desktop_user == 'root' else '/home/' + vm.desktop_user
    vm.sh('echo ID3 > %s/Desktop/song.mp3' % home, ok=True)
    vm.click_text('song.mp3', double=True)
    wait_for(lambda: 'music' in vm.out('ps'), 15, what="Music to open the song")
    check('editor' not in vm.out('ps'), "the song opened in Editor")
    music = vm.wait_window('Music')
    vm.sh('kill %d' % music.pid)
    vm.wait_no_window('Music')
    time.sleep(1)
    vm.click(*vm.wininfo()[1]['chips'][0][1])       # the pinned Files
    files = vm.wait_window('Files', timeout=60)
    vm.click_text('Pictures', files, nth=0, double=True)
    vm.click_text('lake.png', files, double=True)
    vm.wait_window('lake.png', timeout=60)
    check('photos' in vm.out('ps'), "the picture did not open in Photos")


def test_info_column(vm):
    w = vm.wait_window('lake.png')
    vm.key('ctrl', 'i')
    vm.wait_text('Location', w)
    vm.key('home')
    w = vm.wait_window('camera.png')
    for value in ('Example Camera One', '1/250 s, f/8, ISO 160', '35 mm', '46.3636, 14.0938', '14 Aug 2026 17:42'):
        vm.wait_text(value, w, timeout=15)
    _shots(vm, 'info')
    vm.key('right')                                     # a picture that says nothing about a shot
    w = vm.wait_window('hills.png')
    vm.wait_text('640 x 400', w)
    time.sleep(.5)
    check(not [t for t in ('Taken', 'Camera', 'Position') if vm.find_text(t, w)], "lines without a value")
    vm.screendump('photos-info-none')
    vm.key('ctrl', 'i')
    wait_for(lambda: not vm.has_text('Location', w), 10, what="the Info column to close")
    vm.click_text('View')                               # and the same from the top bar
    vm.click_text('Info')
    vm.wait_text('Location', w)


def _raise_files(vm):
    vm.click(*vm.wininfo()[1]['chips'][0][1])           # the pinned Files
    time.sleep(.5)


def test_second_open_shows_the_new_picture(vm):
    w = vm.wait_window('hills.png')                     # running, in Pictures
    files = vm.window('Files')
    _raise_files(vm)                                    # the screen is small: Photos covers Files
    vm.click_text('Home', files, nth=0)                 # another picture, in another folder
    vm.click_text('Desktop', files, double=True)
    vm.click_text('view.png', files, double=True)
    wait_for(lambda: vm.window('view.png', pid=w.pid), 20, what="view.png in the running window")
    vm.wait_text('1 of 1', w, timeout=15)


def test_second_open_keeps_unsaved_changes(vm):
    w = vm.wait_window('view.png')
    vm.key('home')                                      # the only picture; the window has the keyboard
    vm.click_text('View')
    vm.click_text('Info')                               # close the column: the picture gets its room back
    vm.click(w.x + w.w // 2, w.y + w.top + w.h // 2)
    vm.key('e')
    vm.click_text('Draw', w)
    time.sleep(.5)
    cx, cy = w.x + w.w // 2, w.y + w.top + w.h // 2
    vm.drag(cx - 60, cy, cx + 60, cy + 30)
    vm.wait_window('view.png *', timeout=15)
    files = vm.window('Files')
    _raise_files(vm)
    vm.click_text('Pictures', files, nth=0)
    vm.click_text('lake.png', files, double=True)
    vm.wait_text('Save changes to view.png?', timeout=20)
    time.sleep(.5)
    _shots(vm, 'second-open-ask')
    vm.click_text('Cancel')
    time.sleep(1)
    check(vm.window('view.png *', pid=w.pid), "Cancel did not keep the edit")
    _raise_files(vm)
    vm.click_text('lake.png', files, double=True)
    vm.wait_text('Save changes to view.png?', timeout=20)
    time.sleep(.5)
    vm.click_text("Don't save")
    wait_for(lambda: vm.window('lake.png', pid=w.pid), 20, what="lake.png in the running window")
    vm.wait_text('640 x 400', w, exact=False, timeout=15)
