"""Files: thumbnails in the icon view and the preview window on Space (docs/ui/ui-guide.md, docs/apps/images.md
"Previews"), with symbolic links, a damaged file, and a paste that a shutdown has to wait for.

The media are made here with ffmpeg on the host, each in one colour that shows whether it was decoded."""
import os
import re
import shutil
import subprocess
import time

from c3test import *
from c3test import links

BOOT = False
PICS = '/home/tester/Pictures'
MAGENTA, GREEN, CYAN, ORANGE = (255, 0, 255), (0, 200, 0), (0, 200, 200), (255, 140, 0)


def _ffmpeg(*args):
    # no terminal to read, and limits on time and size: a wrong option must not fill the disk
    subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-y', *args[:-1], '-fs', '4M', args[-1]], check=True,
                   stdin=subprocess.DEVNULL, timeout=60)


def _colour(rgb, size, seconds=None):
    source = 'color=c=0x%02x%02x%02x:s=%s' % (rgb + (size,))
    return ['-f', 'lavfi', '-i', source + (':d=%d:r=10' % seconds if seconds else '')]


def _media(folder):
    """{name: bytes} of the files of the test."""
    shutil.rmtree(folder, ignore_errors=True)
    os.makedirs(folder)
    at = lambda name: os.path.join(folder, name)
    tone = ['-f', 'lavfi', '-t', '3', '-i', 'anullsrc=r=44100:cl=mono']       # -t before -i: it limits this input
    _ffmpeg(*_colour(MAGENTA, '1600x900'), '-frames:v', '1', at('a-land.jpg'))
    _ffmpeg(*_colour(GREEN, '600x900'), '-frames:v', '1', at('b-port.png'))
    _ffmpeg(*_colour(CYAN, '640x360', 3), '-c:v', 'libvpx-vp9', '-pix_fmt', 'yuv420p', at('c-film.mp4'))
    _ffmpeg(*_colour(ORANGE, '300x300'), '-frames:v', '1', at('cover.png'))
    _ffmpeg(*tone, '-i', at('cover.png'), '-map', '0:a', '-map', '1:v', '-c:v', 'copy', '-disposition:v',
            'attached_pic', '-metadata', 'title=Orange Song', '-metadata', 'artist=Test Tone', at('d-cover.mp3'))
    _ffmpeg(*tone, '-metadata', 'title=Plain Song', at('e-plain.flac'))
    os.unlink(at('cover.png'))
    files = {name: open(at(name), 'rb').read() for name in os.listdir(folder)}
    files['f-broken.jpg'] = b'\xff\xd8\xff\xe0' + bytes(range(256)) * 40
    files['g-notes.md'] = '# notes\n'
    files['l-folder/a-land.jpg'] = files['a-land.jpg']
    files['l-folder/two.txt'] = 'two\n'
    return files


def _count(vm, window, rgb, name=None):
    """Pixels inside a window that are close to a colour (decoders are not exact)."""
    img = vm.screendump(name)
    n = 0
    for y in range(window.y + window.top, min(img.h, window.y + window.top + window.h)):
        for x in range(window.x, min(img.w, window.x + window.w)):
            if all(abs(a - b) < 40 for a, b in zip(img.px(x, y), rgb)):
                n += 1
    return n


def _files(vm):
    w = vm.window('Files')
    if not w:
        vm.click(*vm.wininfo()[1]['chips'][0][1])               # the pinned Files
        w = vm.wait_window('Files', timeout=90)
        time.sleep(1)
        vm.click_text('Pictures', w, nth=0)
        time.sleep(1)
    return vm.window('Files')


def _select(vm, name):
    """By typing the name: long names wrap, so they are not clicked."""
    time.sleep(1.2)                                              # what was typed before is forgotten
    vm.type(name)
    time.sleep(1.2)                                              # a Space now is not part of the name


def _preview(vm, name):
    _files(vm)
    _select(vm, name)
    vm.key('spc')
    w = vm.wait_window(name, timeout=30)
    time.sleep(2)
    return w


def _helpers(vm):
    return [l.split()[-1] for l in vm.out('ps').splitlines()[1:] if l.split() and l.split()[-1] in ('music', 'video', 'prefs')]


def _cpu(vm, seconds=20):
    """{program: seconds of processor time used in that long}, with only what changed being drawn."""
    vm.sh('settings set ui.full_redraw 0')                       # the text hooks turn it on
    vm._full_redraw = False

    def used():
        out = {}
        for m in re.finditer(r'(\d+):(\d\d)\.(\d\d) (\S+)\s*$', vm.out('ps'), re.M):
            out[m.group(4)] = out.get(m.group(4), 0) + int(m.group(1)) * 60 + int(m.group(2)) + int(m.group(3)) / 100
        return out
    time.sleep(12)                                               # helpers with nothing to do have ended
    before = used()
    time.sleep(seconds)
    return {k: round(v - before.get(k, 0), 2) for k, v in used().items() if v - before.get(k, 0) > 0.005}


def test_thumbnails_and_links(vm):
    if not shutil.which('ffmpeg'):
        raise Skip("needs ffmpeg on the host")
    vm.boot(fresh_disk=True, timeout=90)
    vm.sh('id tester >/dev/null 2>&1 || useradd tester', ok=True)
    media = os.path.join(vm.outdir, 'media')
    links.plant(vm, PICS, {'h-link.jpg': 'a-land.jpg', 'i-gone.jpg': 'nowhere.jpg', 'j-device.jpg': '/dev/zero',
                           'k-loop.jpg': 'k-loop.jpg', 'm-way': 'l-folder'}, _media(media))
    shutil.rmtree(media)                                        # they are on the machine's disk now
    shutil.rmtree(os.path.join(vm.outdir, 'plant'), ignore_errors=True)
    vm.sh('chown -R tester /home/tester', ok=True)
    time.sleep(3)
    vm.sign_in()
    vm.sh('settings set files.view 1; settings set files.icon_size 2', ok=True)
    w = _files(vm)
    for rgb, what in ((MAGENTA, 'the landscape picture'), (GREEN, 'the portrait picture'), (CYAN, 'the video'),
                      (ORANGE, 'the cover')):
        wait_for(lambda: _count(vm, vm.window('Files'), rgb) > 200, 60, step=1, what="the thumbnail of " + what)
    vm.screendump('icons')
    check(_count(vm, vm.window('Files'), MAGENTA) > 2000, "the link to a picture has no thumbnail of its own")
    wait_for(lambda: not _helpers(vm), 40, step=2, what="idle helpers to end")
    vm.note('CPU of a resting icon view in 20 s: %r' % _cpu(vm))


test_thumbnails_and_links.timeout = 600


def test_preview(vm):
    vm.sh('settings set ui.full_redraw 0', ok=True)             # an idle Files is woken by input only
    vm._full_redraw = False
    w = _preview(vm, 'a-land.jpg')
    check(_count(vm, w, MAGENTA, 'preview-landscape') > 40000, "no picture in the preview")
    vm.wait_text('1600 x 900', w, exact=False)
    vm.note('CPU of an open preview of a picture in 20 s: %r' % _cpu(vm))
    vm.key('right')
    w = vm.wait_window('b-port.png', timeout=30)
    time.sleep(2)
    check(_count(vm, w, GREEN, 'preview-portrait') > 40000, "no portrait picture in the preview")
    for name, rgb in (('c-film.mp4', CYAN), ('d-cover.mp3', ORANGE), ('e-plain.flac', None), ('f-broken.jpg', None),
                      ('g-notes.md', None)):
        vm.key('right')
        w = vm.wait_window(name, timeout=30)
        time.sleep(2)
        if rgb:
            check(_count(vm, w, rgb, 'preview-' + name) > 5000, "no picture in the preview of " + name)
        else:
            vm.screendump('preview-' + name)
    vm.key('esc')
    vm.wait_no_window('g-notes.md')
    # Space closes too, and the close button closes it for good
    _preview(vm, 'a-land.jpg')
    vm.key('spc')
    vm.wait_no_window('a-land.jpg')
    w = _preview(vm, 'a-land.jpg')
    vm.click(*w.close)
    time.sleep(2)
    check(vm.window('a-land.jpg') is None, "the preview came back after its close button")


test_preview.timeout = 600


def test_preview_behind_links(vm):
    w = _preview(vm, 'h-link.jpg')
    check(_count(vm, w, MAGENTA) > 40000, "a link to a picture is not previewed")
    vm.key('esc')
    vm.wait_no_window('h-link.jpg')
    for name in ('i-gone.jpg', 'j-device.jpg', 'k-loop.jpg'):
        w = _preview(vm, name)
        vm.screendump('preview-' + name)
        check(w.h < 200, "%s should show the plain icon" % name)
        vm.key('esc')
        vm.wait_no_window(name)
    w = _preview(vm, 'm-way')
    check(not vm.has_text('2 items', w, exact=False), "a folder behind a link was counted")
    vm.key('esc')
    vm.wait_no_window('m-way')
    check(vm.window('Files'), "Files did not survive")


test_preview_behind_links.timeout = 600


def test_the_picture_helper_leaves_settings_alone(vm):
    """Thumbnails of pictures are made by `prefs --previews`: System Settings, one instance per app, must not be
    raised, blocked or taken for running because of it."""
    def settings_windows():
        return [x for x in vm.windows() if x.title == 'System Settings']

    def start_settings():
        vm.click(*vm.wininfo()[1]['start'])
        vm.click_text('System Settings')
        return vm.wait_window('System Settings', timeout=30)

    def another_folder(files):
        time.sleep(12)                                          # the helpers have ended
        vm.click(*files.grip)
        _select(vm, 'l-folder')
        vm.key('ret')
        wait_for(lambda: 'prefs' in _helpers(vm), 20, step=.2, what="the picture helper")

    files = _files(vm)
    another_folder(files)
    settings = start_settings()                                 # while the helper runs
    check_eq(len(settings_windows()), 1, "windows of System Settings")

    def raise_files():
        if not vm.window('Files').focus:                       # its chip would minimize a window in front
            vm.click(*vm.wininfo()[1]['chips'][0][1])          # Settings lies over it
        wait_for(lambda: vm.window('Files').focus, 5, what="Files in front")

    raise_files()
    vm.key('backspace')
    another_folder(vm.window('Files'))
    time.sleep(1)
    check(vm.window('Files').focus, "the helper took the focus from Files")
    check_eq(len(settings_windows()), 1, "windows of System Settings")
    vm.sh('kill %d' % settings.pid)                           # its close button lies under Files
    vm.wait_no_window('System Settings')
    raise_files()
    vm.key('backspace')
    time.sleep(1)


test_the_picture_helper_leaves_settings_alone.timeout = 600


def test_space_in_a_typed_name(vm):
    w = _files(vm)
    before = len(vm.windows())
    time.sleep(1.2)
    vm.type('g n')
    time.sleep(1)
    check_eq(len(vm.windows()), before, "Space in a typed name opened a window")


test_space_in_a_typed_name.timeout = 600


def test_shutdown_waits_for_a_paste(vm):
    """A paste that asks about a taken name stays under way until it is answered."""
    _files(vm)
    _select(vm, 'a-land')
    vm.key('ctrl', 'c')
    _select(vm, 'l-folder')
    vm.key('ret')
    time.sleep(1.5)
    vm.key('ctrl', 'v')
    vm.wait_text('Replace a-land.jpg?', timeout=20)
    vm.open_power_menu()
    vm.click(*vm.wait_text('Shut down').center)
    vm.wait_text('Copying 1 item', timeout=10)
    vm.screendump('shutdown-waits')
    wait_for(lambda: len([x for x in vm.windows() if x.title == 'Files']) == 1, 10, what="one window of Files")
    vm.click_text('Skip')
    vm.wait_off(timeout=30)


test_shutdown_waits_for_a_paste.timeout = 600
