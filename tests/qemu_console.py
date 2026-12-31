"""Boot MeoOS in QEMU without a window and drive its shell over the serial console.

The serial port is QEMU's stdio, so no TCP port is used and several instances can run side by side.
Each instance works on its own disk image.
"""
import os, re, select, subprocess, time

PROMPT = re.compile(rb'\w+@meoos:[^\r\n#$]*[#$] $')
ANSI = re.compile(r'\x1b\[[0-9;]*[A-Za-z]')


class Console:
    def __init__(self, kernel, disk, disk_mb=64, mem='128M', log=None, qemu='qemu-system-aarch64',
                 amd64=False):
        if not os.path.exists(disk):
            with open(disk, 'wb') as f:
                f.truncate(disk_mb << 20)
        self.log = open(log, 'ab') if log else None
        if amd64:       # the PC image, on a q35 machine
            machine = ['qemu-system-x86_64', '-M', 'q35', '-cpu', 'max', '-m', mem, '-kernel', kernel, '-vga', 'none',
                       '-nic', 'none', '-device', 'virtio-rng-pci',
                       '-drive', 'file=%s,if=none,format=raw,id=hd0' % disk, '-device', 'virtio-blk-pci,drive=hd0']
        else:
            machine = [qemu, '-M', 'virt,gic-version=2', '-cpu', 'cortex-a57', '-m', mem, '-kernel', kernel,
                       '-device', 'ramfb', '-device', 'virtio-keyboard-device', '-device', 'virtio-tablet-device',
                       '-device', 'virtio-rng-device',      # entropy: without it no password can be set (no salt)
                       '-global', 'virtio-mmio.force-legacy=false',
                       '-drive', 'file=%s,if=none,format=raw,id=hd0' % disk, '-device', 'virtio-blk-device,drive=hd0']
        self.p = subprocess.Popen(
            machine + ['-display', 'none', '-monitor', 'none', '-serial', 'stdio'],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.buf = b''

    def _read(self, timeout):
        r, _, _ = select.select([self.p.stdout], [], [], timeout)
        if not r:
            return False
        d = os.read(self.p.stdout.fileno(), 65536)
        if not d:
            raise RuntimeError('QEMU exited:\n' + self.buf[-2000:].decode(errors='replace'))
        if self.log:
            self.log.write(d); self.log.flush()
        self.buf += d
        return True

    def wait(self, pattern, timeout=30, settle=0):
        """Wait until the output ends with (bytes regex) pattern; returns everything read since the last call.
        settle: the match only counts when nothing more arrives for that many seconds. The shell prints its
        prompt again whenever it repaints an edited line, so a prompt at the end of what was read so far is
        not yet the prompt after the command."""
        end = time.time() + timeout
        while not pattern.search(self.buf) or (settle and self._read(settle)):
            left = end - time.time()
            if left <= 0:
                raise TimeoutError('no %r within %ds; last output:\n%s'
                                   % (pattern.pattern, timeout, self.buf[-1500:].decode(errors='replace')))
            if not pattern.search(self.buf):
                self._read(min(left, 0.2))
        out, self.buf = self.buf, b''
        return out.decode(errors='replace')

    def send(self, data):
        if isinstance(data, str):
            data = data.encode()
        for i in range(0, len(data), 16):       # the UART receive FIFO is small: do not flood it
            self.p.stdin.write(data[i:i + 16]); self.p.stdin.flush()
            time.sleep(0.004)

    def login(self, user='root', timeout=60):
        self.wait(re.compile(rb'login: '), timeout)     # boot messages of services may follow the prompt
        time.sleep(0.3)
        self.send(user + '\r')
        return self.wait(PROMPT, timeout)

    def run(self, cmd, timeout=30, answers=()):
        """Run one command line; returns (output without the echoed command, seconds until the prompt came back).
        answers: for a command that asks questions, a list of (text to wait for, line to type)."""
        self.buf = b''
        t0 = time.time()
        self.send(cmd + (b'\r' if isinstance(cmd, bytes) else '\r'))     # bytes: a line that is not valid UTF-8
        out = ''
        for prompt, line in answers:
            out += self.wait(re.compile(re.escape(prompt.encode())), timeout)
            time.sleep(0.2)
            self.send(line + '\r')
        out += self.wait(PROMPT, timeout, settle=0.05)
        dt = time.time() - t0
        out = ANSI.sub('', out).replace('\r', '')
        out = out[out.find('\n') + 1:] if '\n' in out else ''
        return out[:out.rfind('\n') + 1], dt

    def close(self):
        try:
            self.p.kill(); self.p.wait(5)
        except Exception:
            pass
        if self.log:
            self.log.close()
