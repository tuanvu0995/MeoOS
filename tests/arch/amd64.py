"""amd64 on QEMU's "q35" PC machine (soc/qemu-pc). Everything the tests need to know about one architecture is
in this file; see docs/development/testing.md ("Adding an architecture")."""

SOC = 'qemu-pc'                         # make SOC=...
UNAME = ('amd64', 'PC')            # what `uname -a` names: architecture and machine
BUILD = 'build-test-amd64'              # default build directory of the test image
KERNEL = 'c3os.bin'                     # QEMU's Multiboot loader takes the flat binary, not the 64-bit ELF
SYMBOLS = 'c3os.elf'                    # the file with the function names, next to KERNEL
QEMU = 'qemu-system-x86_64'
CORES = 1                               # processor cores a normal start gives the machine
MAX_CORES = 32                          # MAX_CPUS of the kernel (soc/qemu-pc/soc.mk)
MEMORY = '2G'                           # the minimum machine MeoOS supports
ADDR2LINE = 'x86_64-elf-addr2line'      # turns addresses of a hung system into function names (optional)
# QEMU "info registers" patterns: program counter and flags. There is no return-address register on this CPU.
REGS = {'pc': r'RIP=([0-9a-f]+)', 'lr': r'RIP=([0-9a-f]+)', 'status': r'RFL=([0-9a-f]+)'}
NIC = 'virtio-net-pci'      # the network card of a test's own -netdev
RUST_TARGET = 'x86_64-unknown-none'          # arch/*/arch.mk: the folder of a package's build
# A network card on QEMU's user network (the guest reaches the test's computer as 10.0.2.2; no host port is opened)
NET_ARGS = ['-netdev', 'user,id=n0', '-device', NIC + ',netdev=n0']
HOST_ADDR = '10.0.2.2'


def smp_args(cores):
    """QEMU arguments for a machine with that many processor cores."""
    return ['-smp', str(cores)]


def irqs_masked(status):
    """Are interrupts off, given the status register?"""
    return not (status & 0x200)         # RFLAGS.IF clear


def qemu_args(kernel, disk, memory):
    """QEMU arguments for the machine, without the console, QMP and display options (the harness adds those).
    The guest's console must be the first serial port."""
    return ['-M', 'q35', '-cpu', 'max', '-m', memory, '-kernel', kernel,
            '-vga', 'none', '-device', 'ramfb', '-device', 'virtio-keyboard-pci', '-device', 'virtio-tablet-pci',
            '-drive', 'file=%s,if=none,format=raw,id=hd0' % disk, '-device', 'virtio-blk-pci,drive=hd0',
            '-device', 'virtio-rng-pci',
            '-nic', 'none']          # without it q35 adds an e1000e card, whose driver logs into the tests' console
