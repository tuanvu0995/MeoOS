#!/usr/bin/env python3
"""GUI test of the Updates page of System Settings, on a headless QEMU.

    tools/update-gui-test.py [build dir]          (default: build-arm64)

Drives the real GUI: pointer events go in through QMP (input-send-event, to the virtio tablet), the
screen comes back with QMP screendump. The serial console is used only to log in, to put the update
files on the data partition, to open the page (prefs Updates) and to read the kernel log
that confirms what the page did. Screenshots (PNG) are written to <build dir>/update-gui/.

The page runs as an ordinary user, who is also the administrator the system asks before an installation:
the test types that account's password into the Administrator dialog.

Steps: status on a fresh system; the Administrator dialog cancelled (nothing installed); a file with a bad signature (error shown, nothing installed); a
large update file whose installation is watched on the screen (progress bar partly filled, the shell
answering meanwhile); a good update installed from the page, Restart with confirmation, new version
confirmed after the restart; an update that cannot boot (rollback result shown after the return).

Watching an installation in flight does not rely on a waiting time: screenshots are taken from the
click until the kernel log reports the end, and the case passes if at least one of them shows a
partly filled progress bar. If the machine is so fast that none does, the case is reported as SKIP
("NOT VERIFIED in this run") and left out of the count: it is never passed without that evidence.

The window is found in each screenshot by the page's button, the only box in the accent color that has the
height of a button; every control is then taken relative to it, from the sizes of docs/ui/design-system.md
(see Page). The file is chosen with the arrow keys. Every click is checked by what it changed on the screen
or in the kernel log, so a layout change fails a step instead of passing unnoticed. What the text on the
page says cannot be read by the script: look at the screenshots for that. The colors are read from
sdk/include/uitheme.h; the test expects the light theme, the default.

Exit status as tools/update-test.py: 0 every case passed, 1 a case failed, 2 the run could not be set
up or had to stop early ("SETUP FAILED: <step>").

Uses no network ports (QMP is a Unix socket in a fresh temporary directory). See docs/system/updates.md."""
import importlib.util, json, os, re, socket, struct, sys, tempfile, time, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
spec = importlib.util.spec_from_file_location("update_test", os.path.join(ROOT, "tools", "update-test.py"))
T = importlib.util.module_from_spec(spec)
spec.loader.exec_module(T)
BUILD = T.BUILD
OUT = os.path.join(BUILD, "update-gui")
LARGE_MB = 12       # size of the update file that is installed only to watch an installation in flight
skipped = []        # cases that could not be observed in this run: reported, neither passed nor failed

def theme_color(name):
    """The RGB of a color token of sdk/include/uitheme.h."""
    text = open(os.path.join(ROOT, "sdk", "include", "uitheme.h"), encoding="utf-8").read()
    v = int(re.search(r"#define UI_DS_%s\s+0x([0-9A-Fa-f]{8})u" % name, text).group(1), 16)
    return ((v >> 16) & 255, (v >> 8) & 255, v & 255)

ACCENT, GREEN = theme_color("PINK"), theme_color("GREEN")
BUTTON_H = 20
USER, PASSWORD = "tester", "secret12"   # the signed-in administrator; letters and digits only (QMP key names)

class Qmp:
    def __init__(self, path):
        for _ in range(100):
            try:
                self.s = socket.socket(socket.AF_UNIX); self.s.connect(path); break
            except OSError:
                time.sleep(0.1)
        self.f = self.s.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")
        self.size = (1, 1)          # screen size in pixels, known after the first screenshot

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n"); self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "return" in r or "error" in r:
                return r

    def move(self, x, y):
        self.cmd("input-send-event", events=[
            {"type": "abs", "data": {"axis": "x", "value": x * 32767 // self.size[0]}},
            {"type": "abs", "data": {"axis": "y", "value": y * 32767 // self.size[1]}}])

    def click(self, x, y):
        self.move(x, y); time.sleep(0.25)
        for down in (True, False):
            self.cmd("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(0.2)
        time.sleep(0.6)

    def key(self, qcode):
        for down in (True, False):
            self.cmd("input-send-event", events=[
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": qcode}}}])
            time.sleep(0.1)
        time.sleep(0.2)

    def shot(self, name):
        """Take a screenshot. It is kept as <name>.png unless the name starts with "_" (a look at the
        screen for the script only, which is also quicker: no PNG is written)."""
        ppm = os.path.join(OUT, name + ".ppm")
        self.cmd("screendump", filename=ppm)
        for _ in range(50):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 100: break
            time.sleep(0.1)
        time.sleep(0.2)
        data = open(ppm, "rb").read()
        os.remove(ppm)
        parts = data.split(b"\n", 3)                # P6, "W H", maxval, pixels
        w, h = map(int, parts[1].split())
        self.size = (w, h)
        scr = Screen(w, h, parts[3])
        if not name.startswith("_"):
            scr.save(name)
        return scr

class Screen:
    """One screenshot: RGB pixels and the searches the test needs."""
    def __init__(self, w, h, px):
        self.w, self.h, self.px = w, h, px

    def at(self, x, y):
        i = (y * self.w + x) * 3
        return tuple(self.px[i:i + 3])

    def save(self, name):
        """Write the screenshot as <name>.png (converted here from the PPM that every QEMU can write)."""
        png = os.path.join(OUT, name + ".png")
        w, h, px = self.w, self.h, self.px
        raw = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
        def chunk(t, d):
            return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
        open(png, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                              + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
        T.log("        screenshot: " + png)

    def boxes(self, color, min_px, left=0):
        """Boxes filled with a color: [(x0, y0, x1, y1)], tallest first. A box may hold text and icons,
        so a row of the screen belongs to one if at least min_px of its pixels have the color; the
        sides are where most of its rows begin and end (stray pixels of the color elsewhere do not count).
        Only the screen from column left on is searched."""
        out, cur = [], None
        def close(c):
            mode = lambda v: max(set(v), key=v.count)
            out.append((mode(c[0]), c[1], mode(c[2]), c[3]))
        for y in range(self.h):
            row = self.px[y * self.w * 3:(y + 1) * self.w * 3]
            xs = [x for x in range(left, self.w) if tuple(row[x * 3:x * 3 + 3]) == color]
            if len(xs) >= min_px:
                if cur and y == cur[3] + 1:
                    cur[0].append(xs[0]); cur[2].append(xs[-1]); cur[3] = y
                    continue
                if cur: close(cur)
                cur = [[xs[0]], y, [xs[-1]], y]
        if cur: close(cur)
        return sorted(out, key=lambda b: b[1] - b[3])

class Page:
    """Where the controls of the Updates page are on the screen. Positions are relative to the window's
    content (720 x 454), which is found by the page's button: it ends at (711, 447) of it."""
    BUTTON_RIGHT, BUTTON_BOTTOM = 711, 447
    DROPDOWN = (618, 148)               # middle of the "Update file" dropdown while nothing is installing
    BAR_X, BAR_W, BAR_Y = 291, 299, 112 # the "Verify" meter, the fourth row of "This system"
    BACKGROUND = (230, 438)             # page background left of the button
    SIDEBAR_W = 210                     # System Settings' list of pages, left of every button
    FILES = 8                           # at least as many as the folder ever holds

    def __init__(self, m):
        self.m = m
        self.ox = self.oy = None
        self.button = None

    def at(self, x, y):
        return self.ox + x, self.oy + y

    def buttons(self, scr, left=0):
        """Boxes in the accent color that are as high as a button, from column left of the screen on."""
        return [b for b in scr.boxes(ACCENT, 24, left) if abs(b[3] - b[1] + 1 - BUTTON_H) <= 2]   # 24: "Restart" is narrow

    def locate(self):
        """Find the window by its button, which must be enabled. True if found."""
        # A button under the pointer is drawn in another color, and it stays so until the window is told
        # that the pointer moved: move to the page's background, or to the screen's corner the first time.
        self.m.move(*(self.at(*self.BACKGROUND) if self.ox is not None else (self.m.size[0] - 2, self.m.size[1] - 2)))
        time.sleep(0.5)
        found = self.buttons(self.m.shot("_locate"))
        if len(found) != 1:
            return False
        x0, y0, x1, y1 = found[0]
        self.button = ((x0 + x1) // 2, (y0 + y1) // 2)
        self.ox, self.oy = x1 + 1 - self.BUTTON_RIGHT, y1 + 1 - self.BUTTON_BOTTOM
        return self.ox >= 0 and self.oy >= 0

    def select(self, n):
        """Choose file n (in the order of the list) with the dropdown."""
        self.m.click(*self.at(*self.DROPDOWN))
        for _ in range(self.FILES):
            self.m.key("up")
        for _ in range(n):
            self.m.key("down")
        self.m.key("ret")
        time.sleep(0.5)
        return True

    def click_install(self):
        self.m.click(*self.button)

    def progress(self, scr):
        """How much of the meter is filled on a screenshot, in percent: 0 if there is no meter."""
        x0, y = self.at(self.BAR_X, self.BAR_Y)
        return sum(1 for x in range(x0, x0 + self.BAR_W) if scr.at(x, y) == GREEN) * 100 // self.BAR_W

    def approve(self, name):
        """Answer the system's Administrator dialog, where the password field has the focus. False if no
        dialog appeared."""
        if self.wait_dialog(name) is None:
            return False
        for c in PASSWORD:
            self.m.key(c)
        self.m.key("ret")
        return True

    def install(self, name="_admin"):
        """Click "Verify and install" and approve as the administrator."""
        self.click_install()
        return self.approve(name)

    def dialog_buttons(self, scr):
        """Accent buttons that are not the page's own. A dialog asks with one such button: the system's
        Administrator dialog dims the page behind it, an app's dialog is a window of its own over the page
        and leaves the page's button as it was."""
        def is_page_button(b):
            return (abs((b[0] + b[2]) // 2 - self.button[0]) <= 4
                    and abs((b[1] + b[3]) // 2 - self.button[1]) <= 4)
        # not the sidebar: its pink icons share rows with a dialog's button and would widen its box
        return [b for b in self.buttons(scr, self.ox + self.SIDEBAR_W) if not is_page_button(b)]

    def wait_dialog(self, name, timeout=10):
        """Wait until a dialog is over the page. Returns the screenshot with it (kept under the given
        name), or None."""
        end = time.time() + timeout
        while time.time() < end:
            if self.dialog_buttons(self.m.shot("_wait")):
                time.sleep(0.3)
                return self.m.shot(name)
            time.sleep(0.3)
        self.m.shot(name)
        return None

    def close_dialog(self):
        self.m.key("esc")
        time.sleep(0.5)

    def click_dialog_button(self, scr):
        """Click the confirming button of the dialog on the screenshot, its only one in the accent color."""
        if scr is None:
            return False
        found = self.dialog_buttons(scr)
        if len(found) != 1:
            return False
        box = found[0]
        self.m.click((box[0] + box[2]) // 2, (box[1] + box[3]) // 2)
        return True

def boot(disk, name, files):
    # in the system's temporary directory: the build directory may be on a filesystem without sockets
    sock = os.path.join(tempfile.mkdtemp(prefix="c3os-qmp-"), "qmp.sock")
    q = T.Qemu(disk, name, files, extra=["-qmp", "unix:%s,server=on,wait=off" % sock,
                                     "-device", "virtio-rng-device"])   # entropy: passwd refuses without it
    return q, Qmp(sock)

def watch_install(page, q, m, done, start, timeout=300):
    """Watch the page from the click on "Verify and install" until the kernel log reports the end of
    the installation (regex done, searched from position start of the log, taken before the click). Returns (the log line or None, the fill of the progress bar on
    each screenshot, the output of "ps" run while the bar was partly filled or "").

    A partly filled bar can only be on the screen while the installation is in flight, so one such
    screenshot shows both that the page is being redrawn during the installation and that progress
    is visible; no fixed waiting time is involved. The first such screenshot is kept as
    3-installing.png, and the shell is asked for the task list at that moment."""
    fills, shell, end = [], "", time.time() + timeout
    while True:
        finished = re.search(done, q.buf[start:])       # read before the screenshot: "in flight" must not include the end
        scr = m.shot("_progress")
        fill = page.progress(scr)
        fills.append(fill)
        if 0 < fill < 98 and not finished and not shell:
            scr.save("3-installing")
            shell = q.cmd("ps")[1]
        if finished or time.time() > end:
            return (finished.group(0) if finished else None), fills, shell

def make_administrator(q):
    q.cmd("useradd " + USER)
    q.send("passwd " + USER)
    for prompt in ("New password: ", "Retype new password: "):
        if not q.expect(prompt, 20):
            T.abort("passwd does not ask for the password of " + USER)
        q.send(PASSWORD)
    if not q.expect("updated successfully", 40) or q.cmd("admin add " + USER)[0] != 0:
        T.abort("make %s an administrator" % USER, T.lines(q.buf[-2000:], "passwd", "admin"))

def open_page(q):
    q.cmd("session login %s -n" % USER)     # past the login screen (docs/ui/login-lock.md)
    q.send("su " + USER)                    # the page runs as that user, not as root
    time.sleep(1)
    q.cmd("prefs Updates &")
    q.send("exit")
    time.sleep(3)

def main():
    os.chdir(ROOT)
    os.makedirs(OUT, exist_ok=True)
    T.OUT = OUT
    T.log("== building: version %s (%s), version %s, version %s that cannot boot" % (T.V1, BUILD, T.V2, T.V3))
    T.make(BUILD, "ab", "VERSION=" + T.V1)
    v2 = T.variant("-v2", "VERSION=" + T.V2)
    v3bad = T.variant("-bootfail", "VERSION=" + T.V3, "UPDATE_DEFS=-DUPDATE_TEST_BOOTFAIL")
    import c3update, c3version
    good = open(v2, "rb").read()
    badsig = os.path.join(OUT, "badsig.upd")
    open(badsig, "wb").write(c3update.build_image(os.urandom(32), good[c3update.HDR_SIZE:], c3version.number(T.V2), "MeoOS-" + T.V2))
    # A large update file, only to watch an installation in flight: correctly signed, so it is
    # installed, but its payload is not a system (it is never started: the good update replaces it).
    # It takes several times as long to install as a real system image.
    large = os.path.join(OUT, "large.upd")
    open(large, "wb").write(c3update.build_image(c3update.load_seed(T.TEST_KEY), os.urandom(LARGE_MB << 20), c3version.number(T.V2), "large-" + T.V2))
    # names chosen so that the list shows them in this order (it shows three rows; the large file is
    # removed again before the fourth one is needed)
    files = [("0-large", large), ("1-badsig", badsig), ("2-good", v2), ("3-bootfail", v3bad)]
    disk = os.path.join(OUT, "disk.img")
    T.run(T.C3UPDATE + ["disk", "-o", disk, os.path.join(BUILD, "system.upd")])

    q, m = boot(disk, "gui-boot1", files)
    page = Page(m)
    if not q.login():
        T.abort("the system does not boot and log in", T.lines(q.buf, "[loader]", "[update]")[-8:])
    q.cmd("mkdir -p /var/upd")
    for n, _ in files:
        rc, out = q.cmd("update fetch %s /var/upd/%s.upd" % (n, n), 300)
        if rc != 0:
            T.abort("copy %s to the data partition (%s)" % (n, "no answer within 300 s" if rc is None else "status %d" % rc),
                    T.lines(out, "update:"))
    make_administrator(q)
    open_page(q)
    m.shot("1-status-fresh")
    found = page.locate()
    T.case("gui1", "page opens on a fresh system and its button is found on the screen (1-status-fresh.png)",
           "prefs" in q.cmd("ps")[1] and found, ["window content at %s,%s" % (page.ox, page.oy)])
    if not found:
        T.abort("the button of the page was not found on the screen; see 1-status-fresh.png")

    # consent refused: Escape in the Administrator dialog
    sel = page.select(2); page.click_install()
    asked = page.wait_dialog("2a-administrator")
    page.close_dialog()
    time.sleep(2)
    _, st = q.cmd("update status")
    T.case("gui2a", "the system asks for an administrator before installing; Escape installs nothing (2a-administrator.png)",
           bool(sel) and asked is not None and "pending -" in st and "[update] writing version" not in q.buf,
           T.lines(st, "boot state:", "last update:"))

    # bad signature: approved like any file, then refused by the kernel
    sel = page.select(1) and page.install()
    rej = q.expect(r"\[update\] REJECTED /var/upd/1-badsig.upd: bad signature", 30)
    time.sleep(1.5)
    shown = page.wait_dialog("2-bad-signature")
    page.close_dialog()
    _, st = q.cmd("update status")
    T.case("gui2", "bad-signature file chosen and installed from the page: refused, nothing pending",
           sel and bool(rej) and shown is not None and "pending -" in st and "was refused: bad signature" in st, T.lines(q.buf, "REJECTED") + T.lines(st, "boot state:", "last update:"))

    # an installation in flight: the large file, watched on the screen from the click to the end
    start = len(q.buf)                      # before the click: a fast installation reports early
    sel = page.select(0) and page.install()
    done, fills, shell = watch_install(page, q, m, r"\[update\] version 0.2.0 installed in slot B, pending[^\n]*", start)
    partial = sorted(set(f for f in fills if 0 < f < 98))
    seen = "progress bar partly filled on %d of %d screenshots (percent: %s)" % (
        sum(1 for f in fills if 0 < f < 98), len(fills), ", ".join(map(str, partial)) or "-")
    if not (sel and done):
        T.case("gui3", "large update installed from the page", False, [seen] + T.lines(q.buf, "[update] writing version", "REJECTED")[-3:])
    elif partial and shell and ("updapply" in shell or "installed in slot B" not in shell):
        T.case("gui3", "large update installed from the page; the page showed its progress while it ran and the shell answered (3-installing.png)",
               "updapply" in shell, [seen, done] + (T.lines(shell, "updapply") or ["no updapply task in the output of ps"]))
    else:
        # Not a pass and not a failure: on this machine the installation was over before a screenshot
        # could show it in flight. Reported, and left out of the count.
        skipped.append("gui3")
        T.log("SKIP  (gui3) the installation ended before the page and the shell could both be looked at in flight: NOT verified in this run")
        T.log("        | " + seen)
        T.log("        | " + done)
    page.wait_dialog("_dialog")             # "Restart now?" after the install: not yet
    page.close_dialog()
    q.cmd("rm /var/upd/0-large.upd")
    time.sleep(3)                           # the page lists the folder again within a second

    # good update
    q.pos = len(q.buf)                      # the large file's lines are behind us
    sel = page.locate() and page.select(1) and page.install()
    done = q.expect(r"\[update\] version 0.2.0 installed in slot B, pending", 180)
    time.sleep(2)
    dialog = page.wait_dialog("5-restart-dialog")
    listed = q.cmd("ls /var/upd")[1]
    T.case("gui3b", "good update installed from the page", bool(sel and done) and "0-large" not in listed,
           T.lines(q.buf, "[update] version 0.2.0 installed")[-1:])
    q.pos = len(q.buf)
    clicked = page.click_dialog_button(dialog)
    asked = q.expect(r"\[update\] restart requested", 20)
    bootb = q.expect(r"\[update\] running system slot B, version 0.2.0[^\n]*", 90)
    after = q.pos
    conf = q.expect(r"\[update\] slot B \(version 0.2.0\) confirmed healthy", 60)
    q.pos = after
    ok = bool(clicked and asked and bootb and conf) and q.login()
    if ok:
        open_page(q)
        m.shot("6-after-restart-version2")
    _, st = q.cmd("update status") if ok else (None, "")
    T.case("gui4", "Restart from the dialog the page shows after an install boots the pending slot; version 0.2.0 confirmed",
           bool(ok) and "Updated from version 0.1.0 to version 0.2.0" in st,
           ["dialog shown and its Restart button clicked: %s" % clicked] +
           T.lines(q.buf, "restart requested", "trying pending", "running system slot B", "confirmed healthy") + T.lines(st, "last update:"))
    if not ok:
        T.abort("the system is not on version 0.2.0 after the restart; the rollback case needs it")

    # update that cannot boot: install and restart from the page, come back after the rollback
    sel = page.locate() and page.select(2) and page.install()
    done = q.expect(r"\[update\] version 0.3.0 installed in slot A, pending", 180)
    time.sleep(2)
    clicked = page.click_dialog_button(page.wait_dialog("_dialog"))
    rb = q.expect(r"\[loader\] ROLLBACK: pending slot A was never confirmed, returning to slot B", 180)
    bootb = q.expect(r"\[update\] running system slot B, version 0.2.0[^\n]*", 60)
    ok = bool(sel and done and clicked and rb and bootb) and q.login()
    time.sleep(3)
    if ok:
        open_page(q)
        m.shot("7-after-rollback")
    _, st = q.cmd("update status") if ok else (None, "")
    T.case("gui5", "failed-boot update installed from the page: rollback, and the result is recorded",
           bool(ok) and "The update to version 0.3.0 failed to start; the system returned to version 0.2.0" in st,
           T.lines(q.buf[-9000:], "ROLLBACK", "running system slot B") + T.lines(st, "last update:"))
    q.kill()
    if skipped:
        T.log("\n== NOT VERIFIED in this run (skipped, not counted below): " + ", ".join(skipped))
    T.summary()

if __name__ == "__main__":
    main()
    T.abort("the run ended without its summary")    # main() always leaves through T.summary() or T.abort()
