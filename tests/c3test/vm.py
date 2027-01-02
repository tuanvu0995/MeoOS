"""One MeoOS virtual machine: QEMU process, serial console, QMP (pointer, keyboard, screendump)."""
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
import zlib


def load_arch(name=None):
    """The per-architecture settings module tests/arch/<ARCH>.py (ARCH from the environment, default arm64)."""
    import importlib.util
    name = name or os.environ.get('ARCH', 'arm64')
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'arch', name + '.py')
    if not os.path.exists(path):
        raise SystemExit("unknown ARCH=%s: there is no %s" % (name, path))
    spec = importlib.util.spec_from_file_location('c3arch_' + name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    mod.NAME = name
    return mod


def cores():
    """Processor cores of the test machine: C3_SMP, or what a normal start gives this architecture."""
    return int(os.environ.get('C3_SMP') or load_arch().CORES)


class TestFailure(Exception):
    pass


class Skip(Exception):
    """Raised by a test that cannot run here (for example: it needs the hooks of a TEST=1 build)."""


def check(cond, msg):
    if not cond:
        raise TestFailure(msg)


def check_eq(got, want, what=""):
    if got != want:
        raise TestFailure("%s: expected %r, got %r" % (what or "value", want, got))


def check_in(needle, hay, what=""):
    if needle not in hay:
        raise TestFailure("%s: %r not found in:\n%s" % (what or "output", needle, hay[-1500:]))


def wait_for(fn, timeout=5.0, step=0.15, what="condition"):
    """Call fn() until it returns something true; that value is returned."""
    end = time.time() + timeout
    last = None
    while time.time() < end:
        last = fn()
        if last:
            return last
        time.sleep(step)
    raise TestFailure("timed out after %.0f s waiting for %s" % (timeout, what))


# QEMU key names for the characters a US keyboard types
_PLAIN = {' ': 'spc', '-': 'minus', '=': 'equal', '[': 'bracket_left', ']': 'bracket_right', '\\': 'backslash',
          ';': 'semicolon', "'": 'apostrophe', '`': 'grave_accent', ',': 'comma', '.': 'dot', '/': 'slash',
          '\n': 'ret', '\t': 'tab'}
_SHIFT = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8', '(': '9', ')': '0',
          '_': 'minus', '+': 'equal', '{': 'bracket_left', '}': 'bracket_right', '|': 'backslash',
          ':': 'semicolon', '"': 'apostrophe', '~': 'grave_accent', '<': 'comma', '>': 'dot', '?': 'slash'}


# 'popup' of wininfo: which popup of the display server is open
POPUP_NONE, POPUP_START, POPUP_APPS, POPUP_QUICK, POPUP_POWER, POPUP_WINDOW_MENU, POPUP_WINDOW_LIST, POPUP_PRIVACY = range(8)


class Window:
    """One line of the wininfo hook. x, y: outer top-left corner; w, h: client size; top: height of the title
    bar plus the menu strip; close/minimize/maximize: centers of the title bar buttons; grip: a point of the
    title bar that is safe to drag or click to focus."""
    def __init__(self, d):
        self.id = int(d['id']); self.pid = int(d['pid'])
        self.x = int(d['x']); self.y = int(d['y']); self.w = int(d['w']); self.h = int(d['h'])
        self.top = int(d['top']); self.z = int(d['z']); self.focus = d['focus'] == '1'
        self.minimized = d['min'] == '1'; self.maximized = d['max'] == '1'
        self.close, self.minimize, self.maximize = (tuple(int(v) for v in d[k].split(',')) for k in ('close', 'minimize', 'maximize'))
        self.grip = (self.x + self.w * 2 // 3, self.close[1])
        self.title = d['title']

    def __repr__(self):
        return "<win %d pid %d %r at %d,%d %dx%d>" % (self.id, self.pid, self.title, self.x, self.y, self.w, self.h)


class Text:
    """A piece of text on screen; x, y are screen coordinates of its box."""
    def __init__(self, pid, x, y, w, h, s):
        self.pid, self.x, self.y, self.w, self.h, self.s = pid, x, y, w, h, s

    @property
    def center(self):
        return (self.x + self.w // 2, self.y + self.h // 2)

    def __repr__(self):
        return "<text %r pid %d at %d,%d>" % (self.s, self.pid, self.x, self.y)


class Image:
    def __init__(self, w, h, rgb):
        self.w, self.h, self.rgb = w, h, rgb

    def px(self, x, y):
        o = (y * self.w + x) * 3
        return (self.rgb[o], self.rgb[o + 1], self.rgb[o + 2])

    def crop_bytes(self, x, y, w, h):
        x = max(0, x); y = max(0, y); w = min(w, self.w - x); h = min(h, self.h - y)
        return b''.join(self.rgb[((y + j) * self.w + x) * 3:((y + j) * self.w + x + w) * 3] for j in range(h))

    def mean(self, x, y, w, h):
        """Average brightness (0-255) of a rectangle."""
        b = self.crop_bytes(x, y, w, h)
        return sum(b) / max(1, len(b))

    def colors(self, x, y, w, h, step=3):
        """Number of distinct colors in a rectangle (sampled): 1 means a flat, empty area."""
        seen = set()
        for j in range(max(0, y), min(self.h, y + h), step):
            for i in range(max(0, x), min(self.w, x + w), step):
                seen.add(self.px(i, j))
        return len(seen)

    def save_png(self, path):
        raw = b''.join(b'\x00' + self.rgb[j * self.w * 3:(j + 1) * self.w * 3] for j in range(self.h))

        def chunk(tag, data):
            return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)
        with open(path, 'wb') as f:
            f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', self.w, self.h, 8, 2, 0, 0, 0)) +
                    chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


class Vm:
    """Settings come from the arguments, the environment, or the architecture file tests/arch/<ARCH>.py:
       ARCH       architecture (default arm64)                  C3_KERNEL   kernel image (default <BUILD>/<arch KERNEL>)
       BUILD      build directory (default from the arch file)  C3_DISK     disk image to use (default: a new one in outdir)
       C3_QEMU    qemu binary (default from the arch file)      C3_SOCKDIR  directory for the serial/QMP sockets
       C3_MEM     guest RAM (default 2G, the minimum machine)   C3_DISK_MB  size of a new disk image (default 64)
       C3_SMP     processor cores (default from the arch file: 2 on arm64)
       C3_QEMU_EXTRA  extra QEMU arguments (e.g. "-vnc :47" to watch a run)
    Every VM has its own sockets (unix sockets in a private temporary directory) and its own disk image, so
    any number of test runs can work at the same time."""

    def __init__(self, outdir, kernel=None, disk=None, name="vm"):
        self.outdir = outdir
        os.makedirs(outdir, exist_ok=True)
        self.arch = load_arch()
        self.kernel = kernel or os.environ.get('C3_KERNEL') or os.path.join(os.environ.get('BUILD') or self.arch.BUILD, self.arch.KERNEL)
        self.disk = disk or os.environ.get('C3_DISK') or os.path.join(outdir, name + '-disk.img')
        self.qemu = os.environ.get('C3_QEMU') or self.arch.QEMU
        self.mem = os.environ.get('C3_MEM') or self.arch.MEMORY
        self.name = name
        self.own_sockdir = 'C3_SOCKDIR' not in os.environ
        self.sockdir = os.environ.get('C3_SOCKDIR') or tempfile.mkdtemp(prefix='c3t')
        self.ser_path = os.path.join(self.sockdir, name + '-ser.sock')
        self.qmp_path = os.path.join(self.sockdir, name + '-qmp.sock')
        self.log_path = os.path.join(outdir, name + '-serial.log')
        self.proc = None
        self.ser = None
        self.qmp = None
        self.buf = ''
        self.total = 0                  # characters received since start (for log positions)
        self.lock = threading.Lock()
        self.qlock = threading.Lock()
        self.reader = None
        self.screen = (800, 600)
        self.disk_mb = None             # size of a new disk image, for a test that needs a small one
        self.desktop_user = 'root'      # whose session the desktop is (sign_in)
        self.shots = 0
        self.user = None
        self.notes = []                 # lines a test wants in the report (numbers it measured)
        self.extra_args = []            # more QEMU arguments for the next start (a network card, ...)
        self._names = {}                # pid -> command name of the tasks this test started (see ended())

    def note(self, text):
        """Show a line under the test's result (measurements worth reading even when the test passes)."""
        self.notes.append(text)

    # ------------------------------------------------------------------ process
    def new_disk(self):
        mb = int(self.disk_mb or os.environ.get('C3_DISK_MB', '64'))
        with open(self.disk, 'wb') as f:
            f.truncate(mb << 20)

    def start(self, fresh_disk=False):
        check(os.path.exists(self.kernel), "kernel image %s not found (build it: make BUILD=build-test TEST=1)" % self.kernel)
        if self.proc is not None:
            self.stop()                 # one machine per Vm: a start replaces the one that is running
        self._full_redraw = False
        if fresh_disk or not os.path.exists(self.disk):
            self.new_disk()
        for p in (self.ser_path, self.qmp_path):
            if os.path.exists(p):
                os.unlink(p)
        args = [self.qemu] + self.arch.qemu_args(self.kernel, self.disk, self.mem) + [
                '-display', 'none', '-monitor', 'none', '-S',      # -S: start paused, so no console output is lost
                '-serial', 'unix:%s,server=on,wait=off' % self.ser_path,
                '-qmp', 'unix:%s,server=on,wait=off' % self.qmp_path]
        args += self.arch.smp_args(cores())
        args += list(self.extra_args) + os.environ.get('C3_QEMU_EXTRA', '').split()
        self.qemu_log = open(os.path.join(self.outdir, self.name + '-qemu.log'), 'ab')
        self.proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=self.qemu_log, stderr=self.qemu_log)
        end = time.time() + 10
        while not (os.path.exists(self.ser_path) and os.path.exists(self.qmp_path)):
            check(self.proc.poll() is None, "QEMU exited at once, see %s" % self.qemu_log.name)
            check(time.time() < end, "QEMU did not create its sockets")
            time.sleep(0.05)
        self.ser = self._connect(self.ser_path)
        self.qmp = self._connect(self.qmp_path)
        self.qf = self.qmp.makefile('rw')
        self.qf.readline()
        self.qmp_cmd('qmp_capabilities')
        self.buf = ''
        self.user = None
        self.reader = threading.Thread(target=self._read, args=(self.ser,), daemon=True)
        self.reader.start()
        self.qmp_cmd('cont')

    def _connect(self, path, timeout=10.0):
        """Connect to one of QEMU's sockets. The socket file appears a moment before QEMU listens on it, so a
        refused connection is tried again (seen on a busy computer)."""
        end = time.time() + timeout
        while True:
            s = socket.socket(socket.AF_UNIX)
            try:
                s.connect(path)
                return s
            except (ConnectionRefusedError, FileNotFoundError):
                s.close()
                check(self.proc.poll() is None, "QEMU exited at once, see %s" % self.qemu_log.name)
                check(time.time() < end, "QEMU does not accept connections on %s" % path)
                time.sleep(0.05)

    def stop(self):
        """Stop this VM's QEMU (only the process this object started)."""
        p, self.proc = self.proc, None
        for s in (self.ser, self.qmp):
            try:
                if s:
                    s.close()
            except OSError:
                pass
        self.ser = self.qmp = None
        if p and p.poll() is None:
            p.send_signal(signal.SIGTERM)
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        if self.reader:
            self.reader.join(2)
            self.reader = None

    def cleanup(self):
        self.stop()
        if self.own_sockdir:
            shutil.rmtree(self.sockdir, ignore_errors=True)

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def power_cut(self):
        """Cut the power: QEMU is killed at once, with no chance to finish anything. Afterwards since() holds
        everything the machine wrote to the console before it died."""
        p = self.proc
        if p and p.poll() is None:
            p.kill()
            p.wait()
            if self.reader:
                self.reader.join(10)        # what QEMU had sent is still in the socket: read it before closing
                if self.reader.is_alive():
                    raise TestFailure('the console was not read to its end after the power cut')
        self.stop()

    def power_cycle(self):
        """Pull the plug and start again with the same disk (the system is not logged in to: boot_again does that)."""
        self.power_cut()
        self.start()

    def boot_again(self, user='root', password=None, timeout=60.0):
        """Start the stopped machine with the same disk and log in."""
        self.boot(fresh_disk=False, user=user, password=password, timeout=timeout)

    def wait_off(self, timeout=20.0):
        """Wait until the machine has switched itself off (QEMU has ended)."""
        end = time.time() + timeout
        while self.proc and self.proc.poll() is None:
            check(time.time() < end, "the machine did not switch off within %.0f s" % timeout)
            time.sleep(0.05)
        self.stop()

    # ------------------------------------------------------------------ serial console
    def _read(self, sock):
        import codecs
        dec = codecs.getincrementaldecoder('utf-8')('replace')
        with open(self.log_path, 'ab') as log:
            while True:
                try:
                    d = sock.recv(65536)
                except OSError:
                    break
                if not d:
                    break
                log.write(d)
                log.flush()
                with self.lock:
                    text = dec.decode(d)
                    self.buf += text
                    self.total += len(text)

    def send(self, text):
        self.ser.sendall(text.encode())

    def mark(self):
        """Position in the console output; pass it to expect()/since()."""
        with self.lock:
            return self.total

    def since(self, mark):
        with self.lock:
            start = len(self.buf) - (self.total - mark)
            return self.buf[max(0, start):]

    def expect(self, pattern, timeout=10.0, mark=None, what=None):
        """Wait until the console output (after mark, default: from now) matches the regex. Returns the match."""
        if mark is None:
            mark = self.mark()
        rx = re.compile(pattern, re.S)
        end = time.time() + timeout
        while True:
            m = rx.search(self.since(mark))
            if m:
                return m
            if time.time() > end:
                raise TestFailure("timed out after %.0f s waiting for %s on the console; last output:\n%s" %
                                  (timeout, what or repr(pattern), self.since(mark)[-800:]))
            if not self.alive():
                raise TestFailure("QEMU is not running")
            time.sleep(0.03)

    def wait_boot(self, timeout=40.0, mark=0):
        """Wait for the login prompt of a starting system."""
        self.expect(r'meoos login: ', timeout, mark=mark, what="the login prompt (boot)")

    def login(self, user='root', password=None, timeout=10.0):
        m = self.mark()
        self.send(user + '\r')
        if password is not None:
            self.expect(r'[Pp]assword: ?', timeout, mark=m)
            time.sleep(0.1)
            m2 = self.mark()
            self.send(password + '\r')
            self.expect(r'[#$] ', timeout, mark=m2, what="a shell prompt after the password")
        else:
            self.expect(r'[#$] ', timeout, mark=m, what="a shell prompt after login")
        self.user = user
        if user == 'root':
            self.sign_in()

    def sign_in(self):
        """Past the login screen, so that the desktop takes input (docs/ui/login-lock.md), without a password, as
        only the console's root may. Where the desktop may run as root it does; where it may not (there is no
        such account to sign in) an ordinary account `tester` is made for it. The serial shell stays root."""
        status, state = self.sh('session')
        # the serial login can be there before the display server is: wait for it
        end = time.time() + 30
        while 'no display' in state and time.time() < end:
            time.sleep(0.5)
            status, state = self.sh('session')
        # searched, not startswith: the display server's start message can land in front of the command's output
        if status != 0 or 'none (login screen)' not in state:
            return                                  # no login screen in this image, or already past it
        if self.sh('session login root -n')[0] == 0:
            self.desktop_user = 'root'
            return
        self.sh('id tester >/dev/null 2>&1 || useradd tester', ok=True)
        self.sh('session login tester -n', ok=True)
        self.desktop_user = 'tester'

    def boot(self, fresh_disk=False, user='root', password=None, timeout=40.0):
        self.start(fresh_disk)
        self.wait_boot(timeout, mark=0)
        self.login(user, password)
        self.expect(r'input device\(s\), [^\n]*\n', 10, mark=0, what="the display server's start message")

    def sh(self, cmd, timeout=15.0, ok=None):
        """Run a shell command on the console. Returns (exit status, output). ok=True/False: check the status.
        A command ending in '&' is started in the background."""
        cmd = cmd.strip()
        m = self.mark()
        if cmd.endswith('&'):
            self.send(cmd + '\r')
            time.sleep(0.25)
            self.send('echo @@"$?"@@\r')
        else:
            self.send(cmd + '; echo @@"$?"@@\r')
        r = self.expect(r'@@(\d+)@@\r?\n.*?[#$] ', timeout, mark=m, what="the end of %r" % cmd)
        out = self.since(m)[:r.start()].replace('\r', '')
        out = out.split('\n', 1)[1] if '\n' in out else ''
        if cmd.endswith('&'):                    # drop the echoed marker command
            out = re.sub(r'[^\n]*echo @@"\$\?"@@\n?', '', out)
            started = re.search(r'\[(\d+)\]', out)
            if started and cmd.split():
                self._names[int(started.group(1))] = cmd.split()[0]
        st = int(r.group(1))
        if ok is True and st != 0:
            raise TestFailure("%r failed with status %d:\n%s" % (cmd, st, out))
        if ok is False and st == 0:
            raise TestFailure("%r succeeded but should have failed:\n%s" % (cmd, out))
        return st, out

    def out(self, cmd, timeout=15.0):
        """Output of a command that must succeed."""
        return self.sh(cmd, timeout, ok=True)[1]

    def reboot(self, user='root', password=None, timeout=40.0):
        m = self.mark()
        self.send('reboot\r')
        self.expect(r'meoos login: ', timeout, mark=m, what="the login prompt after reboot")
        time.sleep(0.2)
        self.login(user, password)
        self.expect(r'input device\(s\), [^\n]*\n', 10, mark=m, what="the display server's start message")

    def need_hooks(self):
        """Skip the calling test unless the image has the test hooks (a TEST=1 build)."""
        if getattr(self, '_hooks', None) is None:
            self._hooks = self.sh('which wininfo')[0] == 0
        if not self._hooks:
            raise Skip("needs the test hooks of a TEST=1 build")

    def heap(self):
        """(bytes used, number of blocks) of the kernel heap, exact."""
        out = self.out('free -b; cat /proc/meminfo')
        return (int(re.search(r'Mem:\s+\d+\s+(\d+)', out).group(1)), int(re.search(r'HeapBlocks:\s+(\d+)', out).group(1)))

    def meminfo(self):
        """Kernel heap figures in kB: {'MemTotal':..,'MemFree':..,'MemUsed':..,'LargestFree':..,'HeapBlocks':..}"""
        out = self.out('cat /proc/meminfo')
        return {k: int(v) for k, v in re.findall(r'(\w+):\s+(\d+)', out)}

    def ps(self):
        """[(pid, state, name)] from ps. States: R running/ready, S sleeping, W waiting, Z ended but not yet collected."""
        out = self.out('ps')
        return [(int(m.group(1)), m.group(2), m.group(3))
                for m in re.finditer(r'^\s*(\d+)\s+\d+\s+\d+\s+(\S)\s+\S+\s+\S+\s+(\S+)', out, re.M)]

    def tasks(self):
        """{pid: name} of the live tasks."""
        return {pid: name for pid, st, name in self.ps() if st != 'Z'}

    def ended(self, pid):
        """Has the task this test started as `pid` ended? A task number is given to the next new task as soon
        as it is free, so "that number is not in the list" is not enough: for tasks started through sh('... &')
        or launch() the name is compared too."""
        cur = self.tasks().get(pid)
        name = self._names.get(pid)
        return cur is None or (name is not None and cur != name)

    def max_tasks(self):
        """Size of the kernel's task table, from the boot log ("max N tasks")."""
        m = re.search(r'max (\d+) tasks', self.since(0)) or re.search(r'max (\d+) tasks', self.out('dmesg'))
        check(m, "the boot log does not say how many tasks the kernel has room for")
        return int(m.group(1))

    # ------------------------------------------------------------------ hang diagnosis
    def cpu_samples(self, n=10, gap=0.2):
        """Where the CPU is, n times: [(pc, return address, interrupts masked)]. Works on a guest that no
        longer answers: the numbers come from QEMU. The register names are in the architecture file."""
        rx = self.arch.REGS
        res = []
        for _ in range(n):
            r = self.qmp_cmd('human-monitor-command', **{'command-line': 'info registers'})
            pc, lr, st = (re.search(rx[k], r) for k in ('pc', 'lr', 'status'))
            if pc:
                res.append((int(pc.group(1), 16), int(lr.group(1), 16) if lr else 0,
                            self.arch.irqs_masked(int(st.group(1), 16)) if st else None))
            time.sleep(gap)
        return res

    def symbolize(self, addrs):
        """{address: 'function file:line'} using addr2line on the kernel image (empty if the tool is missing)."""
        tool = getattr(self.arch, 'ADDR2LINE', None)
        if not tool or not shutil.which(tool) or not addrs:
            return {}
        addrs = sorted(set(addrs))
        try:
            symbols = os.path.join(os.path.dirname(self.kernel), getattr(self.arch, 'SYMBOLS', os.path.basename(self.kernel)))
            out = subprocess.run([tool, '-f', '-e', symbols] + ['0x%x' % a for a in addrs],
                                 capture_output=True, text=True, timeout=20).stdout.split('\n')
        except Exception:
            return {}
        return {a: '%s %s' % (out[2 * i], os.path.basename(out[2 * i + 1])) for i, a in enumerate(addrs) if 2 * i + 1 < len(out)}

    def hang_report(self):
        """Text that says where a system that stopped answering is stuck."""
        samples = self.cpu_samples()
        names = self.symbolize([a for s in samples for a in s[:2]])
        lines = ["CPU samples (program counter <- return address):"]
        for pc, lr, masked in samples:
            lines.append("  %#x %s <- %#x %s%s" % (pc, names.get(pc, ''), lr, names.get(lr, ''),
                                                 '   [interrupts off]' if masked else ''))
        if samples and all(s[2] for s in samples):
            lines.append("interrupts were off in every sample: the timer cannot run, so no task is ever woken")
        return '\n'.join(lines)

    # ------------------------------------------------------------------ QMP
    def qmp_cmd(self, execute, **arguments):
        with self.qlock:
            msg = {'execute': execute}
            if arguments:
                msg['arguments'] = arguments
            self.qf.write(json.dumps(msg) + '\n')
            self.qf.flush()
            while True:
                line = self.qf.readline()
                if not line:
                    raise TestFailure("QMP connection closed")
                r = json.loads(line)
                if 'return' in r:
                    return r['return']
                if 'error' in r:
                    raise TestFailure("QMP %s: %s" % (execute, r['error'].get('desc')))

    def move(self, x, y):
        w, h = self.screen
        self.qmp_cmd('input-send-event', events=[
            {'type': 'abs', 'data': {'axis': 'x', 'value': min(32767, (x * 32768 + 16384) // w)}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': min(32767, (y * 32768 + 16384) // h)}}])
        time.sleep(0.08)

    def button(self, down, button='left'):
        self.qmp_cmd('input-send-event', events=[{'type': 'btn', 'data': {'down': down, 'button': button}}])
        time.sleep(0.06)

    def click(self, x, y, button='left', double=False):
        self.move(x, y)
        for _ in range(2 if double else 1):
            self.button(True, button)
            self.button(False, button)
        time.sleep(0.15)

    def drag(self, x0, y0, x1, y1, steps=6):
        self.move(x0, y0)
        self.button(True)
        for i in range(1, steps + 1):
            self.move(x0 + (x1 - x0) * i // steps, y0 + (y1 - y0) * i // steps)
        self.button(False)
        time.sleep(0.15)

    def scroll(self, x, y, lines):
        """Mouse wheel over (x, y): lines > 0 scrolls up."""
        self.move(x, y)
        b = 'wheel-up' if lines > 0 else 'wheel-down'
        for _ in range(abs(lines)):
            self.button(True, b)
            self.button(False, b)

    def key(self, *qcodes):
        """Press a key combination, e.g. key('ctrl', 's'), key('ret'), key('backspace')."""
        ev = [{'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': k}}} for k in qcodes]
        self.qmp_cmd('input-send-event', events=ev)
        time.sleep(0.03)
        ev = [{'type': 'key', 'data': {'down': False, 'key': {'type': 'qcode', 'data': k}}} for k in reversed(qcodes)]
        self.qmp_cmd('input-send-event', events=ev)
        time.sleep(0.05)

    def type(self, text):
        """Type text on the GUI keyboard (US layout, ASCII)."""
        for c in text:
            if c in _PLAIN:
                self.key(_PLAIN[c])
            elif c in _SHIFT:
                self.key('shift', _SHIFT[c])
            elif c.isupper():
                self.key('shift', c.lower())
            elif c.isalnum():
                self.key(c)
            else:
                raise TestFailure("cannot type %r" % c)

    def screendump(self, name=None):
        """Take a screenshot; returns an Image. With a name it is also saved as <outdir>/<name>.png."""
        tmp = os.path.join(self.sockdir, self.name + '-shot.ppm')
        self.qmp_cmd('screendump', filename=tmp)
        with open(tmp, 'rb') as f:
            data = f.read()
        os.unlink(tmp)
        m = re.match(rb'P6\s+(\d+)\s+(\d+)\s+(\d+)\s', data)
        check(m, "screendump is not a PPM image")
        img = Image(int(m.group(1)), int(m.group(2)), data[m.end():])
        if name:
            img.save_png(os.path.join(self.outdir, name + '.png'))
        return img

    # ------------------------------------------------------------------ GUI through the test hooks
    def wininfo(self):
        """(windows back to front, info) from the wininfo hook. info: 'start' and 'power' (centers of the logo
        cell and of the last cell of the bar, which opens the quick controls), 'popup' (POPUP_* below), 'bar'
        (height), 'pointer', 'bell' and 'bt' (centers of their cells in the bar), 'chips' ([(window id, center)] of the app chips in the bar) and, while the quick
        controls are open, 'quick_power' (center of their power button); 'signs' is [(kind, center, width)] of the privacy signs."""
        out = self.out('wininfo')
        wins, info = [], {'chips': [], 'signs': []}
        for line in out.split('\n'):
            if line.startswith('win '):
                head, title = line.split(' title=', 1)
                d = dict(kv.split('=', 1) for kv in head.split()[1:])
                d['title'] = title
                wins.append(Window(d))
            elif line.startswith('chip '):
                d = dict(kv.split('=', 1) for kv in line.split()[1:])
                info['chips'].append((int(d['id']), tuple(int(v) for v in d['at'].split(','))))
            elif line.startswith('sign '):
                d = dict(kv.split('=', 1) for kv in line.split(' label=')[0].split()[1:])
                info['signs'].append((int(d['kind']), tuple(int(v) for v in d['at'].split(',')), int(d['w'])))
            elif line.startswith('screen '):
                d = dict(kv.split('=', 1) for kv in line.split()[1:])
                self.screen = (int(d['w']), int(d['h']))
                info['bar'] = int(d['bar'])
                info['pointer'] = tuple(int(v) for v in d['pointer'].split(','))
            elif line.startswith('bar '):
                d = dict(kv.split('=', 1) for kv in line.split()[1:])
                info['start'] = tuple(int(v) for v in d['start'].split(','))
                info['power'] = tuple(int(v) for v in d['power'].split(','))
                info['popup'] = int(d['popup'])
                if 'snd' in d:
                    info['snd'] = tuple(int(v) for v in d['snd'].split(','))
                if 'bt' in d:
                    info['bt'] = tuple(int(v) for v in d['bt'].split(','))
                if 'bell' in d:
                    info['bell'] = tuple(int(v) for v in d['bell'].split(','))
            elif line.startswith('quick '):
                info['quick_power'] = tuple(int(v) for v in line.split('=', 1)[1].split(','))
        return wins, info

    def open_power_menu(self):
        """Open the power menu as a user does: the quick controls, then their power button."""
        self.click(*self.wininfo()[1]['power'])
        info = self.wininfo()[1]
        check_eq(info['popup'], POPUP_QUICK, "popup after a click on the last cell of the bar")
        self.click(*info['quick_power'])
        check_eq(self.wininfo()[1]['popup'], POPUP_POWER, "popup after a click on the power button")

    def windows(self):
        return self.wininfo()[0]

    def window(self, title=None, pid=None):
        """The topmost window whose title contains `title` (or owned by pid), or None."""
        for w in reversed(self.windows()):
            if (title is None or title.lower() in w.title.lower()) and (pid is None or w.pid == pid):
                return w
        return None

    def wait_window(self, title=None, pid=None, timeout=8.0):
        return wait_for(lambda: self.window(title, pid), timeout, what="a window %r" % (title or pid))

    def wait_no_window(self, title=None, pid=None, timeout=8.0):
        wait_for(lambda: self.window(title, pid) is None, timeout, what="window %r to close" % (title or pid))

    def texts(self, ms=700):
        """All text on screen, in screen coordinates (uidump hook)."""
        if not self._full_redraw:
            # an app draws only what changed, and the hook sees only what is drawn: have every frame drawn
            self.out('settings set ui.full_redraw 1')
            self._full_redraw = True
        wins, _ = self.wininfo()
        by_pid = {}
        for w in wins:
            by_pid.setdefault(w.pid, []).append(w)      # one window per app, and its dialog
        out = self.out('uidump %d' % ms, timeout=10 + ms / 1000)
        res = []
        for m in re.finditer(r'^text pid=(\d+) x=(-?\d+) y=(-?\d+) w=(\d+) h=(\d+) of=(\d+)x(\d+) s=(.*)$', out, re.M):
            pid, x, y, w, h, sw, sh = (int(m.group(i)) for i in range(1, 8))
            own = by_pid.get(pid, [])
            # the window whose content has the size of the surface the text was drawn into
            win = next((c for c in own if 0 <= c.w - sw <= 2 and 0 <= c.h - sh <= 1), own[0] if own else None)
            if win:
                x += win.x
                y += win.y + win.top
            res.append(Text(pid, x, y, w, h, m.group(8)))
        return res

    def find_text(self, label, win=None, exact=True, nth=0, texts=None):
        """The nth text equal to (or containing) label, optionally only inside a window. None if absent.
        Counting goes top to bottom, then left to right; nth=-1 is the one drawn last (a dialog's button
        when the window behind it has a button with the same label)."""
        found = []
        for t in (texts if texts is not None else self.texts()):
            if win is not None and t.pid != win.pid:
                continue
            if (t.s == label) if exact else (label in t.s):
                found.append(t)
        if nth == -1:
            return found[-1] if found else None
        found.sort(key=lambda t: (t.y, t.x))
        return found[nth] if len(found) > nth else None

    def wait_text(self, label, win=None, exact=True, timeout=6.0, nth=0):
        return wait_for(lambda: self.find_text(label, win, exact, nth), timeout, step=0.05,
                        what="the text %r on screen" % label)

    def has_text(self, label, win=None, exact=True):
        return self.find_text(label, win, exact) is not None

    def click_text(self, label, win=None, exact=True, nth=0, timeout=6.0, dx=0, dy=0, double=False):
        """Click the middle of a label (a button, tab, list row, menu or popup item); dx/dy shift the point."""
        t = self.wait_text(label, win, exact, timeout, nth)
        cx, cy = t.center
        self.click(cx + dx, cy + dy, double=double)
        return t

    def close_window(self, win, timeout=6.0):
        """Click the close button of a window and wait until the window is gone."""
        win = self.window(pid=win.pid) or win
        self.click(*win.close)
        self.wait_no_window(pid=win.pid, timeout=timeout)

    def close_all_windows(self):
        """Best effort clean-up between tests: kill every app that owns a window."""
        for w in self.windows():
            self.sh('kill %d' % w.pid)
        wait_for(lambda: not self.windows(), 6, what="all windows to close")

    def launch(self, cmd, title=None, timeout=8.0):
        """Start a GUI app from the shell; returns its window."""
        before = {w.id for w in self.windows()}
        self.sh(cmd + ' &')

        def new():
            for w in reversed(self.windows()):
                if w.id not in before and (title is None or title.lower() in w.title.lower()):
                    return w
            return None
        w = wait_for(new, timeout, what="the window of %r" % cmd)
        self._names[w.pid] = cmd.split()[0]
        return w
