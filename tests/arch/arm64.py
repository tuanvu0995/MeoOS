"""ARM64 on QEMU's "virt" machine. Everything the tests need to know about one architecture is in this file;
see docs/development/testing.md ("Adding an architecture")."""

SOC = 'qemu-virt'                       # make SOC=...
UNAME = ('arm64', 'QEMU virt')          # what `uname -a` names: architecture and machine
BUILD = 'build-test'                    # default build directory of the test image
KERNEL = 'c3os.elf'                     # image inside the build directory, given to QEMU with -kernel
QEMU = 'qemu-system-aarch64'
CORES = 2                               # processor cores a normal start gives the machine (soc/qemu-virt/soc.mk)
MAX_CORES = 8                           # MAX_CPUS of the kernel (include/smp.h)
MEMORY = '2G'                           # the minimum machine MeoOS supports
ADDR2LINE = 'aarch64-elf-addr2line'     # turns addresses of a hung system into function names (optional)
# QEMU "info registers" patterns: program counter, return address, status register
REGS = {'pc': r'PC=([0-9a-f]+)', 'lr': r'X30=([0-9a-f]+)', 'status': r'PSTATE=([0-9a-f]+)'}


NIC = 'virtio-net-device'   # the network card of a test's own -netdev
RUST_TARGET = 'aarch64-unknown-none-softfloat'          # arch/*/arch.mk: the folder of a package's build
# A network card on QEMU's user network (the guest reaches the test's computer as 10.0.2.2; no host port is opened)
NET_ARGS = ['-netdev', 'user,id=n0', '-device', NIC + ',netdev=n0']
HOST_ADDR = '10.0.2.2'


def smp_args(cores):
    """QEMU arguments for a machine with that many processor cores."""
    return ['-smp', str(cores)]


def irqs_masked(status):
    """Are interrupts off, given the status register?"""
    return bool(status & 0x80)          # PSTATE.I


def qemu_args(kernel, disk, memory):
    """QEMU arguments for the machine, without the console, QMP and display options (the harness adds those).
    The guest's console must be the first serial port."""
    return ['-M', 'virt,gic-version=2', '-cpu', 'cortex-a57', '-m', memory, '-kernel', kernel,
            '-device', 'ramfb', '-device', 'virtio-keyboard-device', '-device', 'virtio-tablet-device',
            '-global', 'virtio-mmio.force-legacy=false',
            '-device', 'virtio-rng-device',     # as `make qemu`; without it no password can be set
            '-drive', 'file=%s,if=none,format=raw,id=hd0' % disk, '-device', 'virtio-blk-device,drive=hd0']
