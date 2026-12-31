"""Buffers as large as the screen are pages of the pool, not blocks of the kernel heap, so that a larger screen
needs more RAM and nothing else (kernel/screenmem.c). The same checks run at any screen size the image was built
with (GUI_W, GUI_H)."""
from c3test import *


def _one_screen_kb(vm):
    vm.wininfo()                        # reads the screen size
    w, h = vm.screen
    return w * h * 4 // 1024


def _check_heap(vm, when):
    mem = vm.meminfo()
    if not mem['PagesTotal']:
        raise Skip("this platform has no page pool: the buffers are in the heap")
    one = _one_screen_kb(vm)
    vm.note("%s: kernel heap %d kB of %d used, one screen is %d kB" % (when, mem['KernelUsed'], mem['KernelHeap'], one))
    check(mem['KernelUsed'] < one, "%s: the kernel heap holds %d kB, a screen-sized buffer (%d kB) is in it" %
          (when, mem['KernelUsed'], one))


def test_screen_buffers_are_not_in_the_kernel_heap(vm):
    _check_heap(vm, "idle desktop")


def test_three_windows_maximize(vm):
    windows = []
    for cmd in ('editor /root/screen.txt', 'explorer', 'taskmgr'):
        w = vm.launch(cmd, timeout=20)
        vm.click(*vm.window(pid=w.pid).maximize)
        wait_for(lambda: vm.window(pid=w.pid).maximized, 6, what="%s to be maximized" % cmd)
        windows.append(w)
    for w in windows:
        m = vm.window(pid=w.pid)
        check_eq((m.w, m.y + m.top + m.h), (vm.screen[0], vm.screen[1]), "size of a maximized window")
    _check_heap(vm, "three maximized windows")
    for w in windows:
        vm.sh('kill %d' % w.pid)
    wait_for(lambda: not vm.windows(), 8, what="all windows to close")


def test_desktop_starts_on_virtio_gpu(vm):
    # virtio-gpu comes before ramfb (drivers/display_core.c), so adding the device is enough
    vm.stop()
    # highmem-ecam is a property of the ARM "virt" machine only
    virt = ['-machine', 'highmem-ecam=off'] if vm.arch.SOC == 'qemu-virt' else []
    vm.extra_args = virt + ['-device', 'virtio-gpu-pci']
    try:
        vm.boot(fresh_disk=False)
        check_in('virtio-gpu', vm.buf, "the display server's start message")
        _check_heap(vm, "idle desktop on virtio-gpu")
    finally:
        vm.stop()
        vm.extra_args = []
        vm.boot(fresh_disk=False)
