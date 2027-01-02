#!/usr/bin/env python3
"""Updating one system app without the kernel, on QEMU (docs/system/app-kernel-split.md).

    make BUILD=build-arm64 SYSAPP_TEST=1 && make -C senfs tool
    python3 tools/sysapp-qemu-test.py build-arm64 [output dir]

The app is the Clock. Its "update" is another program of the same build, the ssh client, which prints its usage
where the Clock opens a window: so it is seen which of the two runs, and nothing has to be built for the test. A
second one faults at its first instruction. The kernel is never rebuilt. amd64: build with SOC=qemu-pc; the
system is recognized by the build directory's c3os.bin."""
import os
import shutil
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, 'c3pkg'))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'sdk', 'tools'))   # the SDK's tools
import c3pkg                                                                                  # noqa: E402
import qemu_test as q                                                                         # noqa: E402
import sysapp                                                                                 # noqa: E402

PC = os.path.exists(os.path.join(q.BUILD, 'c3os.bin')) and os.path.isdir(os.path.join(q.BUILD, 'soc/qemu-pc'))
ARCH = 'x86_64' if PC else 'aarch64'
COPY = '/data/system/apps/clock/current'
USAGE = 'usage: ssh'
note = q.note


class Vm(q.Vm):
    def start(self):
        if not PC:
            return super().start()
        real = subprocess.Popen

        def pc(args, **kw):
            serial = args.index('-serial')
            return real([os.environ.get('QEMU', 'qemu-system-x86_64'), '-M', 'q35', '-cpu', 'max', '-m', '2G',
                         '-smp', os.environ.get('QEMU_SMP', '4'), '-kernel', os.path.join(q.BUILD, 'c3os.bin'),
                         '-vga', 'none', '-device', 'ramfb', '-device', 'virtio-rng-pci',
                         '-device', 'virtio-keyboard-pci', '-device', 'virtio-tablet-pci',
                         '-drive', 'file=%s,if=none,format=raw,id=hd0' % q.DISK, '-device', 'virtio-blk-pci,drive=hd0',
                         '-display', 'none', '-monitor', 'none', '-S'] + args[serial:], **kw)
        subprocess.Popen = pc
        try:
            super().start()
        finally:
            subprocess.Popen = real


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def entry_offset(elf):
    """Where in the file the instruction at the entry point is (ELF64)."""
    entry, phoff = struct.unpack_from('<QQ', elf, 24)
    size, count = struct.unpack_from('<HH', elf, 54)
    for i in range(count):
        kind, _, offset, vaddr, _, filesz = struct.unpack_from('<IIQQQQ', elf, phoff + i * size)
        if kind == 1 and vaddr <= entry < vaddr + filesz:
            return offset + entry - vaddr
    sys.exit('no segment holds the entry point')


def package(elf, version, key='pkg-test-vendor.key'):
    seed = c3pkg.load_seed(os.path.join(q.BUILD, 'keys', key))
    record = sysapp.record(elf, 'clock', sysapp.number(version), 0, sysapp.ARCHES[ARCH], sysapp.interface_version(),
                           c3pkg.load_seed(os.path.join(q.BUILD, 'keys', 'pkg-test-vendor.key')))
    return c3pkg.system_package({'id': 'clock', 'name': 'Clock', 'version': version}, elf, record, seed, ARCH)


def starts(vm):
    """Start the clock from the console: what it printed, and whether it is running as the window program."""
    status, out = vm.sh('clock > /tmp/clock.out 2>&1 &')
    time.sleep(3.0)
    _, out = vm.sh('cat /tmp/clock.out')
    _, procs = vm.sh('ps')
    running = any('clock' in line for line in procs.splitlines())
    vm.sh('pkill clock || killall clock')
    time.sleep(0.5)
    return out, running


def factory(vm):
    out, running = starts(vm)
    return USAGE not in out and running, out


def updated(vm):
    out, _ = starts(vm)
    return USAGE in out, out


def console(vm, since):
    with vm.lock:
        return vm.buf[since:]


def installs(vm, name):
    return vm.sh('pkg install %s/%s.c3pkg' % (q.INBOX, name), 180)


def main():
    shutil.rmtree(q.OUT, ignore_errors=True)
    os.makedirs(q.OUT)
    subprocess.check_call([q.SENFS, 'mkfs', q.DISK, '--create', '256M'], stdout=subprocess.DEVNULL)
    ssh = read(os.path.join(q.BUILD, 'sysimg', 'ssh.elf'))
    faulting = bytearray(ssh)
    at = entry_offset(ssh)
    faulting[at:at + 4] = b'\x0f\x0b\x0f\x0b' if PC else bytes(4)          # ud2 / udf #0
    q.put('v11.c3pkg', package(ssh, '1.1.0'))
    q.put('v105.c3pkg', package(ssh, '1.0.5'))
    q.put('other.c3pkg', package(ssh, '1.3.0', 'pkg-test.key'))
    q.put('faults.c3pkg', package(bytes(faulting), '1.2.0'))
    damaged = bytearray(ssh)
    damaged[at] ^= 0x01
    with open(os.path.join(q.OUT, 'damaged.elf'), 'wb') as f:
        f.write(damaged)

    vm = Vm()
    try:
        vm.boot()
        ok, out = factory(vm)
        note(ok, 'before any update the factory Clock runs', out)
        st, out = installs(vm, 'other')
        note(st != 0, 'a package not signed by the vendor is refused', out)
        st, out = installs(vm, 'v11')
        note(st == 0, 'version 1.1.0 installs', out)
        st, out = vm.sh('pkg info clock')
        note('1.1.0' in out, 'pkg info shows 1.1.0', out)
        ok, out = updated(vm)
        note(ok, 'the updated copy runs, the kernel as it was', out)
        st, out = vm.sh('rm %s/app.sys' % COPY)
        note(st != 0 and vm.sh('ls %s/app.sys' % COPY)[0] == 0, 'root cannot remove a file of the copy', out)
        st, out = installs(vm, 'v105')
        note(st != 0, 'an older version is refused', out)
        vm.kill()

        vm.boot()
        ok, out = updated(vm)
        note(ok, 'after a restart the updated copy still wins', out)
        st, out = vm.sh('pkg revert clock', 120)
        note(st == 0, 'pkg revert', out)
        ok, out = factory(vm)
        note(ok, 'after pkg revert the factory Clock runs', out)
        st, out = installs(vm, 'v11')
        note(st == 0, 'the highest version installs again', out)
        vm.sh('sync')
        vm.kill()

        subprocess.check_call([q.SENFS, 'put', q.DISK, os.path.join(q.OUT, 'damaged.elf'), COPY + '/app.elf'],
                              stdout=subprocess.DEVNULL)
        vm.boot()
        since = vm.pos()
        starts(vm)                          # the start that finds the damaged page may fail
        note('[sysupdate] clock' in console(vm, since), 'a damaged copy is found and said', console(vm, since)[-600:])
        ok, out = factory(vm)
        note(ok, 'then the factory Clock runs', out)

        st, out = installs(vm, 'faults')
        note(st == 0, 'version 1.2.0, which faults at once, installs', out)
        since = vm.pos()
        for _ in range(3):
            starts(vm)
        note('keeps crashing' in console(vm, since), 'three faults are told', console(vm, since)[-600:])
        ok, out = factory(vm)
        note(ok, 'after three faults the factory Clock runs', out)
    finally:
        vm.kill()
        shutil.rmtree(vm.dir, ignore_errors=True)
    os.unlink(q.DISK)
    print('\n%d checks, %d failed' % (len(q.results), q.results.count(False)))
    sys.exit(1 if False in q.results else 0)


if __name__ == '__main__':
    main()
