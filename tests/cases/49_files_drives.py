"""Files: USB drives. A SenFS stick is plugged into the running machine, opened, written to and ejected; a stick
in use is not ejected; one that is pulled out leaves its row and its tabs behind."""
import os
import re
import struct
import subprocess
import time
import uuid
import zlib

from c3test import *

ROOT = '/root/drives'
ROW_MARK_X = 136        # the middle of a sidebar row's mark, from the window's left edge
SIDEBAR_Y = 60          # below this the texts are not those of the title bar and the toolbar


def _machine(vm):
    """A machine with a USB controller and an empty sidebar list of drives."""
    args = ['-device', 'qemu-xhci,id=xhci']
    if vm.extra_args != args or not vm.alive():
        vm.extra_args = args
        vm.sticks = 0
        vm.plugged = []
        vm.nodes = {}
        vm.replugs = 0
        vm.boot(fresh_disk=True, timeout=90)


def _senfs(vm):
    """The host's senfs tool, built once."""
    build = os.path.abspath(os.path.join(vm.outdir, 'senfs'))
    tool = os.path.join(build, 'senfs')
    if not os.path.exists(tool):
        subprocess.run(['make', '-C', 'senfs', 'tool', 'BUILD=' + build], check=True, capture_output=True)
    return tool


def _stick(path, volume, label):
    """A disk image as Disks erases one: a GPT with one SenFS partition, its name the label."""
    with open(volume, 'rb') as f:
        data = f.read()
    sectors, first = len(data) // 512, 2048
    total = first + sectors + 2048
    kind = uuid.UUID(bytes_le=bytes.fromhex('adb2b6448e24b346a85b3a7e77decae0'))
    entry = struct.pack('<16s16sQQQ72s', kind.bytes_le, uuid.uuid4().bytes_le, first, first + sectors - 1, 0,
                        label.encode('utf-16-le'))
    entries, disk = entry.ljust(128 * 128, b'\0'), uuid.uuid4()

    def header(this, other, at):
        def pack(crc):
            return struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, crc, 0, this, other, 34, total - 34,
                               disk.bytes_le, at, 128, 128, zlib.crc32(entries))
        return pack(zlib.crc32(pack(0))).ljust(512, b'\0')

    mbr = bytearray(512)
    mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\0\x02\0', 0xEE, b'\xff\xff\xff', 1, total - 1)
    mbr[510:512] = b'\x55\xaa'
    with open(path, 'wb') as f:
        f.truncate(total * 512)
        f.write(bytes(mbr) + header(1, total - 1, 2) + entries)
        f.seek(first * 512)
        f.write(data)
        f.seek((total - 33) * 512)
        f.write(entries + header(total - 1, 1, total - 33))


def _plug(vm, label, size='64M', slow=0, faulty=False, slow_reads=0):
    """Plug in a new stick; returns its name in QEMU."""
    vm.sticks += 1
    name = 'stick%d' % vm.sticks
    path = os.path.abspath(os.path.join(vm.outdir, name + '.img'))
    subprocess.run([_senfs(vm), 'mkfs', path + '.volume', '--create', size, '--label', label], check=True,
                   capture_output=True)
    _stick(path, path + '.volume', label)
    os.unlink(path + '.volume')
    vm.qmp_cmd('blockdev-add', **{'driver': 'raw', 'node-name': name,
                                  'file': {'driver': 'file', 'filename': path}})
    drive = name
    if slow:                                                # bytes a second the stick takes
        vm.qmp_cmd('object-add', **{'qom-type': 'throttle-group', 'id': 'limit-' + name, 'limits': {'bps-write': slow}})
        drive = name + '-slow'
        vm.qmp_cmd('blockdev-add', **{'driver': 'throttle', 'node-name': drive, 'throttle-group': 'limit-' + name,
                                      'file': name})
    if slow_reads:
        vm.qmp_cmd('object-add', **{'qom-type': 'throttle-group', 'id': 'reads-' + name,
                                    'limits': {'iops-read': slow_reads}})
        drive = name + '-few'
        vm.qmp_cmd('blockdev-add', **{'driver': 'throttle', 'node-name': drive, 'throttle-group': 'reads-' + name,
                                      'file': name})
    if faulty:                                              # reads well, and cannot store what it was given
        drive = name + '-faulty'
        vm.qmp_cmd('blockdev-add', **{'driver': 'blkdebug', 'node-name': drive, 'image': name,
                                      'inject-error': [{'event': 'none', 'iotype': 'flush', 'errno': 5}]})
    vm.qmp_cmd('device_add', driver='usb-storage', drive=drive, bus='xhci.0', id='dev-' + name, removable=True)
    vm.plugged.append(name)
    vm.nodes[name] = drive
    return name


def _replug(vm, name):
    """Plug the same stick in again, as it was left."""
    vm.replugs += 1
    again = '%s-again%d' % (name, vm.replugs)
    vm.qmp_cmd('device_add', driver='usb-storage', drive=vm.nodes[name], bus='xhci.0', id='dev-' + again,
               removable=True)
    vm.plugged.append(again)
    return again


def _random(vm, path, pieces):
    """A file of that many times 64 KB; returns its digest."""
    vm.sh('dd if=/dev/urandom of=%s bs=65536 count=%d' % (path, pieces), timeout=60, ok=True)
    return _digest(vm, path)


def _digest(vm, path):
    return re.search(r'\b[0-9a-f]{64}\b', vm.sh('sha256sum %s' % path, timeout=60)[1]).group(0)


def _copied(vm):
    """Wait for the Copying window to have come and gone."""
    wait_for(lambda: len(vm.windows()) > 1, 10, step=.05, what="the Copying window")
    wait_for(lambda: len(vm.windows()) == 1, 60, step=.05, what="the copy to be done")


def _hold(vm, x0, y0, x1, y1):
    """Drag from the first point to the second and keep the button down."""
    vm.move(x0, y0)
    vm.button(True)
    for i in range(1, 9):
        vm.move(x0 + (x1 - x0) * i // 8, y0 + (y1 - y0) * i // 8)


def _pull(vm, name):
    vm.qmp_cmd('device_del', id='dev-' + name)
    vm.plugged.remove(name)


def _files(vm, folder=ROOT):
    w = vm.launch('explorer %s' % folder, 'Files')
    vm.wait_text('Places', w, timeout=20)
    return w


def _fresh(vm):
    _machine(vm)
    vm.close_all_windows()
    for name in list(vm.plugged):
        _pull(vm, name)
    time.sleep(1)
    vm.sh('rm -rf %s /root/.appdata/files; mkdir -p %s; printf hello > %s/a.txt' % (ROOT, ROOT, ROOT), ok=True)


def _there(vm, path, yes=True):
    want = 'yes' if yes else 'no'
    wait_for(lambda: vm.sh('test -e "%s" && echo yes || echo no' % path)[1].strip().endswith(want), 15,
             what="%s there: %s" % (path, want))


def _row(vm, w, label, nth=0):
    """The sidebar's row of a drive."""
    def find():
        rows = [t for t in vm.texts() if t.pid == w.pid and t.s == label and t.x < w.x + ROW_MARK_X and t.y > w.y + SIDEBAR_Y]
        rows.sort(key=lambda t: t.y)
        return rows[nth] if len(rows) > nth else None
    return wait_for(find, 15, what="a row %r in the sidebar" % label)


def _no_row(vm, w, label):
    wait_for(lambda: not [t for t in vm.texts()
                        if t.pid == w.pid and t.s == label and t.x < w.x + ROW_MARK_X and t.y > w.y + SIDEBAR_Y], 15,
             what="the row %r to go" % label)


def _mark(vm, w, row):
    vm.click(w.x + ROW_MARK_X, row.center[1])


def _says(vm, w, text):
    vm.wait_text(text, w, exact=False, timeout=15)


def _open(vm, w, label):
    vm.click(*_row(vm, w, label).center)
    _says(vm, w, 'This folder is empty')


def test_a_stick_is_opened_copied_to_and_ejected(vm):
    _fresh(vm)
    w = _files(vm)
    _plug(vm, 'PHOTOS')
    row = _row(vm, w, 'PHOTOS')                             # without a mount: a click makes it
    vm.click(*vm.wait_text('a.txt', w).center)
    vm.key('ctrl', 'c')
    _open(vm, w, 'PHOTOS')
    vm.key('ctrl', 'v')
    _there(vm, '/volumes/PHOTOS/a.txt')
    _says(vm, w, '1 item')
    _mark(vm, w, _row(vm, w, 'PHOTOS'))
    _no_row(vm, w, 'PHOTOS')                                # still plugged in, no longer a drive
    _there(vm, '/volumes/PHOTOS', False)
    vm.wait_text('drives', w, timeout=15)                   # the tab went home


def test_a_stick_in_use_is_not_ejected(vm):
    _fresh(vm)
    w = _files(vm)
    _plug(vm, 'BUSY')
    _open(vm, w, 'BUSY')
    vm.sh('printf x > /volumes/BUSY/held; sleep 8 < /volumes/BUSY/held &', ok=True)
    vm.key('meta_l', 'e')
    _says(vm, w, 'BUSY is in use')
    _says(vm, w, 'Close its files, then try again.')
    vm.screendump('drive-in-use')
    _there(vm, '/volumes/BUSY/held')
    time.sleep(8)
    vm.click_text('Try again', w)
    _there(vm, '/volumes/BUSY', False)
    _no_row(vm, w, 'BUSY')


def test_a_stick_with_an_open_named_pipe_is_not_ejected(vm):
    """Needs the test programs (make TEST_IMAGE=1); skipped otherwise."""
    _fresh(vm)
    if vm.sh('which fifotest')[0]:
        raise Skip('this image has no fifotest (build with TEST_IMAGE=1)')
    w = _files(vm)
    _plug(vm, 'PIPE')
    _open(vm, w, 'PIPE')
    vm.sh('fifotest hold /volumes/PIPE/fifo &', ok=True)
    _there(vm, '/volumes/PIPE/fifo')
    vm.key('meta_l', 'e')
    _says(vm, w, 'PIPE is in use')
    _there(vm, '/volumes/PIPE/fifo')
    time.sleep(8)
    vm.click_text('Try again', w)
    _there(vm, '/volumes/PIPE', False)                      # the pipe that nobody has open is only a name
    _no_row(vm, w, 'PIPE')


def test_eject_takes_every_tab_in_the_drive_home(vm):
    _fresh(vm)
    w = _files(vm)
    _plug(vm, 'TABS')
    _open(vm, w, 'TABS')
    vm.key('ctrl', 't')
    row = _row(vm, w, 'TABS')
    vm.click(*row.center, button='right')
    vm.key('meta_l', 'i')                                   # the key of the open menu: the drive's Info
    wait_for(lambda: len(vm.windows()) == 2, 10, what="the Info window of the drive")
    info = next(x for x in vm.windows() if x.pid != w.pid)
    vm.wait_text('TABS', info, exact=False)
    vm.close_window(info)
    vm.click(*_row(vm, w, 'TABS').center, button='right')
    vm.click_text('Eject')
    _there(vm, '/volumes/TABS', False)
    wait_for(lambda: vm.find_text('TABS', w) is None, 15, what="no tab and no row of the drive")


def test_a_pulled_stick_leaves_folder_not_found(vm):
    _fresh(vm)
    w = _files(vm)
    name = _plug(vm, 'PULLED')
    _open(vm, w, 'PULLED')
    _pull(vm, name)
    _says(vm, w, 'Folder not found')
    _says(vm, w, '/volumes/PULLED')
    _no_row(vm, w, 'PULLED')
    check(vm.find_text('Unpin', w) is None, "a button on the page of a drive that is gone")
    # another stick in the same folder is not shown in its place
    _plug(vm, 'PULLED')
    row = _row(vm, w, 'PULLED')
    vm.click(*row.center)
    vm.wait_text('This folder is empty', w, timeout=15)


def test_a_pull_during_a_copy_is_said(vm):
    # 96 MB onto a stick slowed to 4 MB/s: the pull comes while the copy waits for it
    _fresh(vm)
    vm.sh('cd %s; printf 0123456789abcdef > big; for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21; '
          'do cat big big > big2; mv big2 big; done; cp big big2; cp big big3' % ROOT, timeout=60, ok=True)
    w = _files(vm)
    name = _plug(vm, 'COPY', size='160M', slow=4 << 20)
    row = _row(vm, w, 'COPY')
    vm.click(*vm.wait_text('a.txt', w).center)
    vm.key('ctrl', 'a')
    vm.key('ctrl', 'c')
    _open(vm, w, 'COPY')
    vm.key('ctrl', 'v')
    time.sleep(1.5)
    _pull(vm, name)
    _says(vm, w, 'COPY was removed')
    _says(vm, w, 'not copied.')
    time.sleep(1)
    check(vm.find_text('Input/output error') is None, "the Copying window says it too")
    vm.screendump('drive-removed')
    vm.click_text('OK', w)
    _says(vm, w, 'Folder not found')
    wait_for(lambda: len(vm.windows()) == 1, 10, what="the Copying window to go")
    check(not vm.ended(w.pid), "Files ended")


def test_two_sticks_of_one_label(vm):
    _fresh(vm)
    w = _files(vm)
    _plug(vm, 'SAME')
    _plug(vm, 'SAME')
    first = _row(vm, w, 'SAME')
    second = _row(vm, w, 'SAME', 1)
    vm.click(*first.center)
    _says(vm, w, 'This folder is empty')
    vm.click(*second.center)
    _row(vm, w, 'SAME 2')
    _there(vm, '/volumes/SAME 2')


def test_a_read_only_drive(vm):
    # a disk inside the machine is mounted read-only; QEMU's USB sticks are all writable to the system
    vm.outdir_abs = os.path.abspath(vm.outdir)
    volume, path = vm.outdir_abs + '/inside.volume', vm.outdir_abs + '/inside.img'
    subprocess.run([_senfs(vm), 'mkfs', volume, '--create', '64M', '--label', 'INSIDE'], check=True,
                   capture_output=True)
    _stick(path, volume, 'INSIDE')
    vm.close_all_windows()
    # formatted first and alone: of a blank disk and another the system cannot tell which is its own
    vm.extra_args = []
    vm.boot(fresh_disk=True, timeout=90)
    vm.sh('sync', ok=True)
    blk = 'virtio-blk-pci' if load_arch().SOC == 'qemu-pc' else 'virtio-blk-device'
    vm.extra_args = ['-drive', 'file=%s,if=none,format=raw,id=inside' % path, '-device', blk + ',drive=inside']
    vm.boot(timeout=90)
    check_in('is the root', vm.since(0), 'which disk the system started from')
    vm.sh('mkdir -p %s; printf hello > %s/a.txt' % (ROOT, ROOT), ok=True)
    d = vm.launch('disks', 'Disks')
    vm.click_text('Virtio disk', d, timeout=20)               # the other disk, in the list at the left
    vm.click_text('Mount', d)
    _there(vm, '/volumes/INSIDE')
    vm.close_window(d)
    w = _files(vm)
    x, y = vm.wait_text('a.txt', w, timeout=15).center
    _hold(vm, x, y, *_row(vm, w, 'INSIDE').center)
    vm.button(False)
    time.sleep(1)
    check_eq(len(vm.windows()), 1, "a copy onto a read-only drive")
    _there(vm, '/volumes/INSIDE/a.txt', False)
    vm.click(*_row(vm, w, 'INSIDE').center)
    _says(vm, w, 'Read only, ')
    vm.screendump('drive-read-only')
    vm.click_text('File')
    vm.click_text('New folder')
    time.sleep(.5)
    check(vm.find_text('untitled folder', w) is None, "a folder was made on a read-only drive")
    vm.key('esc')


def test_a_copy_shown_as_done_is_on_the_stick(vm):
    _fresh(vm)
    want = _random(vm, ROOT + '/big', 128)                  # 8 MB, four seconds on this stick
    w = _files(vm)
    name = _plug(vm, 'DONE', size='160M', slow=2 << 20)
    row = _row(vm, w, 'DONE')
    vm.click(*vm.wait_text('big', w).center)
    vm.key('ctrl', 'c')
    _open(vm, w, 'DONE')
    free = vm.wait_text(' free', w, exact=False).s          # of the stick, not of the 64 MB system disk
    check(re.match(r'1[345]\d(\.\d)?M free$', free), "free space of a 160 MB stick: %r" % free)
    vm.key('ctrl', 'v')
    _copied(vm)
    _pull(vm, name)                                         # at once: no time for anything written late
    _says(vm, w, 'Folder not found')
    time.sleep(1)
    _replug(vm, name)
    vm.click(*_row(vm, w, 'DONE').center)
    vm.wait_text('big', w, timeout=15)
    check_eq(_digest(vm, '/volumes/DONE/big'), want, "what the stick holds")


def test_a_move_shown_as_done_is_on_the_stick(vm):
    _fresh(vm)
    want = _random(vm, ROOT + '/big', 128)
    vm.sh('mkdir %s/empty' % ROOT, ok=True)
    w = _files(vm)
    name = _plug(vm, 'MOVED', size='160M', slow=2 << 20)
    row = _row(vm, w, 'MOVED')
    vm.click(*vm.wait_text('a.txt', w).center)
    vm.key('ctrl', 'a')
    vm.key('ctrl', 'x')
    _open(vm, w, 'MOVED')
    vm.key('ctrl', 'v')
    _copied(vm)
    _pull(vm, name)
    _there(vm, ROOT + '/big', False)
    time.sleep(1)
    _replug(vm, name)
    vm.click(*_row(vm, w, 'MOVED').center)
    vm.wait_text('big', w, timeout=15)
    check_eq(_digest(vm, '/volumes/MOVED/big'), want, "what the stick holds")
    _there(vm, '/volumes/MOVED/empty')
    _there(vm, '/volumes/MOVED/a.txt')


def test_a_stick_being_written_is_not_ejected(vm):
    _fresh(vm)
    _random(vm, ROOT + '/big', 128)
    w = _files(vm)
    _plug(vm, 'SLOW', size='160M', slow=1 << 20)
    row = _row(vm, w, 'SLOW')
    vm.click(*vm.wait_text('big', w).center)
    vm.key('ctrl', 'c')
    _open(vm, w, 'SLOW')
    vm.key('ctrl', 'v')
    wait_for(lambda: len(vm.windows()) > 1, 10, step=.05, what="the Copying window")
    vm.click(w.x + w.w // 2, w.y + w.h - 8)                 # the focus back to Files
    vm.screendump('drive-clock')
    _mark(vm, w, _row(vm, w, 'SLOW'))                       # a still clock: it takes no click
    vm.click_text('File')
    vm.click_text('Eject')                                  # off
    vm.key('esc')
    time.sleep(1)
    _there(vm, '/volumes/SLOW')
    check(vm.find_text('in use', exact=False) is None, "a dialog about the drive in use")
    wait_for(lambda: len(vm.windows()) == 1, 60, what="the copy to be done")
    _mark(vm, w, _row(vm, w, 'SLOW'))
    _there(vm, '/volumes/SLOW', False)


def test_a_write_that_fails_is_the_copys_error(vm):
    _fresh(vm)
    w = _files(vm)
    name = _plug(vm, 'FAULTY', faulty=True)
    row = _row(vm, w, 'FAULTY')
    vm.click(*vm.wait_text('a.txt', w).center)
    vm.key('ctrl', 'c')
    _open(vm, w, 'FAULTY')
    vm.key('ctrl', 'v')
    vm.wait_text('Cannot write to the drive', exact=False, timeout=30)
    vm.screendump('drive-write-error')


def test_a_drag_onto_a_pulled_stick_does_nothing(vm):
    _fresh(vm)
    w = _files(vm)
    name = _plug(vm, 'GONE')
    _open(vm, w, 'GONE')
    vm.click(*vm.wait_text('Home', w).center)
    vm.click(*vm.wait_text('drives', w).center, double=True)
    row = _row(vm, w, 'GONE')
    x, y = vm.wait_text('a.txt', w).center
    _hold(vm, x, y, *row.center)
    _pull(vm, name)
    time.sleep(1)
    vm.button(False)
    time.sleep(1)
    check(not vm.ended(w.pid), "Files ended")
    _there(vm, ROOT + '/a.txt')
    _there(vm, '/volumes/GONE', False)
    vm.wait_text('a.txt', w)


def test_a_slow_disk_does_not_hold_the_window(vm):
    _fresh(vm)
    vm.sh('mkdir %s/inside; printf x > %s/inside/there.txt' % (ROOT, ROOT), ok=True)
    w = _files(vm)
    vm.click(*vm.wait_text('inside', w).center)
    x, y = vm.wait_text('inside', w).center
    _plug(vm, 'SLUGGISH', slow_reads=8)                     # eight reads a second: the list takes seconds
    time.sleep(2)                                           # the stick is found, and being looked at
    vm.click(x, y, double=True)
    vm.wait_text('there.txt', w, timeout=1.5)
    wait_for(lambda: vm.find_text('SLUGGISH', w) is not None, 120, step=1, what="the row, in the end")


test_a_slow_disk_does_not_hold_the_window.timeout = 180
