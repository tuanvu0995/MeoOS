"""What a picture's Info window says about it: the values of its EXIF block, read by the picture helper. The
samples are made here with invented values."""
import base64
import os
import re
import shutil
import struct
import subprocess
import time

from c3test import *
from c3test import links

# a 64 x 48 JPEG of one colour
PLAIN = base64.b64decode(
    '/9j/4AAQSkZJRgABAgAAAQABAAD//gAQTGF2YzYzLjI0LjEwMAD/2wBDAAgQEBMQExYWFhYWFhoYGhsbGxoaGhobGxsdHR0iIiId'
    'HR0bGx0dICAiIiUmJSMjIiMmJigoKDAwLi44ODpFRVP/xABMAAEBAAAAAAAAAAAAAAAAAAAAAgEBAQAAAAAAAAAAAAAAAAAAAAYQ'
    'AQAAAAAAAAAAAAAAAAAAAAARAQAAAAAAAAAAAAAAAAAAAAD/wAARCAAwAEADASIAAhEAAxEA/9oADAMBAAIRAxEAPwCgFGmgAAAA'
    'AAAAAAAAAAAAAAAAAH//2Q==')
ASCII, SHORT, LONG, RATIONAL = 2, 3, 4, 5
LABELS = ('Taken', 'Camera', 'Lens', 'Exposure', 'Focal', 'Position')


def _exif(main, shot=(), gps=(), picture=PLAIN, thumbnail=b''):
    """A JPEG with an EXIF block of these entries: (tag, type, count, bytes) in the first directory, in the
    camera's and in the position's, with a small JPEG of the picture if one is given."""
    tiff = bytearray(b'II*\0' + struct.pack('<I', 8))

    def directory(entries, links):
        at = len(tiff)
        entries = sorted(entries + [(tag, LONG, 1, b'\0\0\0\0') for tag in links])
        data_at = at + 2 + 12 * len(entries) + 4
        data, slots = bytearray(), {}
        tiff.extend(struct.pack('<H', len(entries)))
        for tag, kind, count, value in entries:
            if len(value) > 4:
                tiff.extend(struct.pack('<HHII', tag, kind, count, data_at + len(data)))
                data.extend(value)
            else:
                slots[tag] = len(tiff) + 8
                tiff.extend(struct.pack('<HHI', tag, kind, count) + value.ljust(4, b'\0'))
        tiff.extend(b'\0\0\0\0' + data)
        return slots

    subs = [(tag, list(entries)) for tag, entries in ((0x8769, shot), (0x8825, gps)) if entries]
    slots = directory(list(main), [tag for tag, _ in subs])
    for tag, entries in subs:
        tiff[slots[tag]:slots[tag] + 4] = struct.pack('<I', len(tiff))
        directory(entries, [])
    if thumbnail:
        # the second directory, linked from the end of the first: where the small JPEG is and how long
        first = 8
        link = first + 2 + 12 * struct.unpack_from('<H', tiff, first)[0]
        struct.pack_into('<I', tiff, link, len(tiff))
        at = len(tiff) + 2 + 2 * 12 + 4
        tiff.extend(struct.pack('<HHHIIHHII', 2, 0x0201, LONG, 1, at, 0x0202, LONG, 1, len(thumbnail)) + b'\0\0\0\0')
        tiff.extend(thumbnail)
    body = b'Exif\0\0' + bytes(tiff)
    return picture[:2] + b'\xff\xe1' + struct.pack('>H', len(body) + 2) + body + picture[2:]


def _text(tag, value):
    return (tag, ASCII, len(value) + 1, value.encode() + b'\0')


def _fractions(tag, *values):
    return (tag, RATIONAL, len(values), b''.join(struct.pack('<II', n, d) for n, d in values))


ALL = _exif([_text(0x010F, 'Acme'), _text(0x0110, 'Box 1')],
            [_text(0x9003, '2001:02:03 04:05:06'), _text(0xA434, 'Acme 35mm'), _fractions(0x829A, (1, 250)),
             _fractions(0x829D, (8, 1)), (0x8827, SHORT, 1, struct.pack('<H', 160)), _fractions(0x920A, (35, 1))],
            [_text(1, 'N'), _fractions(2, (46, 1), (21, 1), (4896, 100)),
             _text(3, 'E'), _fractions(4, (14, 1), (5, 1), (3768, 100))])
SOME = _exif([_text(0x0110, 'Box 1')], [_fractions(0x829D, (28, 10))])
DAMAGED = b'\xff\xd8\xff\xe1\xff\xffExif\0\0II*\0' + bytes(range(256))


def _write(vm, path, data):
    encoded = base64.b64encode(data).decode()
    vm.sh('rm -f /tmp/s.b64', ok=True)
    for i in range(0, len(encoded), 160):
        vm.sh('echo %s >> /tmp/s.b64' % encoded[i:i + 160], ok=True)
    vm.sh('base64 -d /tmp/s.b64 > %s' % path, ok=True)


def _info(vm, name, data):
    _write(vm, '/root/' + name, data)
    return vm.launch('fileinfo /root/' + name, name)


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what="the window's task to end")


def test_info_of_a_picture_shows_what_the_file_says(vm):
    w = _info(vm, 'all.jpg', ALL)
    vm.wait_text('Position', w, timeout=30)
    for value in ('3 Feb 2001 04:05', 'Acme Box 1', 'Acme 35mm', '1/250 s, f/8, ISO 160', '35 mm',
                  '46.3636, 14.0938'):
        check(vm.wait_text(value, w), "the Info window does not say %s" % value)
    full = vm.window(pid=w.pid).h
    _close(vm, w)
    w = _info(vm, 'some.jpg', SOME)
    vm.wait_text('Camera', w, timeout=30)
    check(vm.wait_text('f/2.8', w), "a single part of the exposure")
    for label in ('Taken', 'Lens', 'Focal', 'Position'):
        check(vm.find_text(label, w) is None, "a row without a value: %s" % label)
    check(full - vm.window(pid=w.pid).h == 4 * 20, "the window is not as high as its rows")
    _close(vm, w)


def test_info_without_anything_to_say_is_as_before(vm):
    for name, data in (('none.jpg', PLAIN), ('broken.jpg', DAMAGED)):
        w = _info(vm, name, data)
        vm.wait_text('Location', w)
        time.sleep(8)                                # longer than the helper takes, or is given
        for label in LABELS:
            check(vm.find_text(label, w) is None, "%s: a row %s" % (name, label))
        _close(vm, w)


def photo():
    """A camera's kind of JPEG, invented here: 1200 x 800, over 100 KB, with a thumbnail and EXIF values."""
    def jpeg(size, quality):
        return subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i', 'mandelbrot=s=' + size, '-frames:v', '1',
                               '-q:v', quality, '-qmin', '1', '-f', 'mjpeg', '-'], check=True, stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, timeout=60).stdout

    return _exif([_text(0x010F, 'Acme'), _text(0x0110, 'Box 1')],
                 [_text(0x9003, '2001:02:03 04:05:06'), _text(0xA434, 'Acme 35mm'), _fractions(0x829A, (1, 250)),
                  _fractions(0x829D, (8, 1)), (0x8827, SHORT, 1, struct.pack('<H', 160)), _fractions(0x920A, (35, 1))],
                 [_text(1, 'N'), _fractions(2, (46, 1), (21, 1), (4896, 100)),
                  _text(3, 'E'), _fractions(4, (14, 1), (5, 1), (3768, 100))],
                 picture=jpeg('1200x800', '1'), thumbnail=jpeg('160x108', '8'))


def test_info_of_a_large_picture_has_its_size_in_pixels_and_when_it_changed(vm):
    if not shutil.which('ffmpeg'):
        raise Skip("needs ffmpeg on the host")
    data = photo()
    check(len(data) > 100 * 1024, "the sample is too small: %d bytes" % len(data))
    links.plant(vm, '/root/photo', {}, {'lake.jpg': data})
    shutil.rmtree(os.path.join(vm.outdir, 'plant'), ignore_errors=True)
    vm.sh('cp /root/photo/lake.jpg /root/lake.jpg', ok=True)    # a file put on the disk from outside has no time
    w = vm.launch('fileinfo /root/lake.jpg', 'lake.jpg')
    vm.wait_text('Position', w, timeout=30)
    check(vm.wait_text('1200 x 800', w), "no size in pixels")
    # the head shows the picture itself (many colors in the 48 px square), not the icon of a picture
    wait_for(lambda: vm.screendump().colors(w.x + 9, w.y + w.top + 8, 46, 48, 2) > 16, 15, what="the picture in the head")
    texts = [t.s for t in vm.texts() if t.pid == w.pid]
    check(any(re.fullmatch(r'\d+K \(\d+,\d{3} bytes\)', t) for t in texts), "no size in bytes: %r" % texts)
    check(any(re.fullmatch(r'\d{1,2} [A-Z][a-z]{2} \d{4} \d\d:\d\d', t) and not t.startswith('3 Feb 2001') for t in texts),
          "no time of the last change: %r" % texts)
    _close(vm, w)
