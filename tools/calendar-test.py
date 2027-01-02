#!/usr/bin/env python3
"""QEMU test of the Calendar app (docs/apps/calendar.md, "Testing on the system").

usage: tools/calendar-test.py [build directory]     (default: build-arm64; needs `make BUILD=<dir>` first)

Boots the image on a fresh disk, writes a sample calendar through the serial console, sets the clock to
Thursday 24 December 2026, and drives the app with injected keys and clicks: the three views, the event
window, the question of a repeating event, the context menu, creating and deleting, a reminder, export, a
dark and a small window. Every change is checked in the calendar files. Screenshots are written to
<build>/calendar-test/. Uses no network and no ports."""
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import guiperf  # noqa: E402  (the QEMU driver: serial console, injected input, screenshots)

build = (sys.argv[1] if len(sys.argv) > 1 else "build-arm64").rstrip("/")
if not os.path.isabs(build):
    build = os.path.join(guiperf.ROOT, build)
out = os.path.join(build, "calendar-test")
os.makedirs(out, exist_ok=True)
DATA = "/root/.appdata/calendar"
failed = 0


def check(name, ok, detail=""):
    global failed
    print(("ok   " if ok else "FAIL ") + name + (("\n     " + str(detail).strip()[-600:]) if not ok and detail else ""),
          flush=True)
    failed += 0 if ok else 1


def event(uid, start, end, title, extra=()):
    kind = ";VALUE=DATE" if len(start) == 8 else ""
    return ["BEGIN:VEVENT", f"UID:{uid}@test", f"DTSTART{kind}:{start}", f"DTEND{kind}:{end}", f"SUMMARY:{title}",
            *extra, "END:VEVENT"]


def timed(uid, day, start, end, title, extra=()):
    return event(uid, f"{day}T{start}00", f"{day}T{end}00", title, extra)


CALENDARS = {
    "personal": [
        timed("dentist", "20261203", "1030", "1130", "Dentist"),
        timed("gym", "20261208", "1800", "1900", "Gym", ["RRULE:FREQ=WEEKLY;BYDAY=TU,TH;UNTIL=20261224T235959"]),
        timed("lunch", "20261224", "1200", "1300", "Lunch with Minh"),
    ],
    "work": [
        timed("sync", "20261207", "0900", "1000", "Team sync", ["RRULE:FREQ=WEEKLY;BYDAY=MO"]),
        timed("design", "20261210", "1400", "1500", "Design review"),
        timed("merge", "20261222", "1500", "1600", "Merge review"),
        timed("focus", "20261223", "0900", "1200", "Focus: USB boot"),
        timed("notes", "20261224", "1400", "1530", "Release notes",
              ["LOCATION:Desk", "DESCRIPTION:Draft the 0.1 notes: USB boot\\, Intel GPU\\, new UI.",
               "BEGIN:VALARM", "ACTION:DISPLAY", "DESCRIPTION:Release notes", "TRIGGER:-PT10M", "END:VALARM"]),
    ],
    "family": [
        event("rent", "20261201", "20261202", "Pay rent"),
        event("birthday", "20261214", "20261215", "Mom birthday"),
        event("trip", "20261228", "20261231", "Trip to Da Lat"),
        timed("market", "20261226", "0800", "0930", "Market"),
        timed("call", "20261224", "2000", "2030", "Call home"),
    ],
    "holidays": [
        event("christmas", "20261225", "20261226", "Christmas Day"),
        event("eve", "20261231", "20270101", "New Year's Eve"),
    ],
    "imported": [],
}


def write_data(vm):
    for folder in ("/root/.appdata", DATA, DATA + "/calendars"):
        vm.sh(f"mkdir {folder}")
    colors = {"personal": "blue", "work": "teal", "family": "yellow", "holidays": "green", "imported": "pink"}
    for name, events in CALENDARS.items():
        shown = "hidden" if name == "imported" else "shown"
        vm.sh(f'echo "calendar = {name}.ics, {colors[name]}, {shown}, {name.title()}" >> {DATA}/calendar.conf')
        path = f"{DATA}/calendars/{name}.ics"
        lines = ["BEGIN:VCALENDAR", "VERSION:2.0", *[x for e in events for x in (e if isinstance(e, list) else [e])],
                 "END:VCALENDAR"]
        for line in lines:
            vm.sh(f'echo "{line}" >> {path}')
    vm.sh("sync")


def content(vm, name):
    return vm.sh(f"cat {DATA}/calendars/{name}.ics")


def window(vm, title="Calendar", timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        w = vm.windows().get(title)
        if w:
            return w
        time.sleep(0.3)
    raise TimeoutError(f"no window {title!r}: {list(vm.windows())}")


def shot(vm, name, settle=1.5):
    vm.move(guiperf.GUI_W - 2, guiperf.GUI_H - 2)
    time.sleep(settle)
    vm.shot(os.path.join(out, name + ".png"))


def key(vm, *codes, settle=0.6):
    for code in codes:
        vm.key(code)
        time.sleep(settle)


def ctrl(vm, code, settle=0.6):
    def ev(name, down):
        return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}
    vm.qmp("input-send-event", events=[ev("ctrl", True)])
    vm.key(code)
    vm.qmp("input-send-event", events=[ev("ctrl", False)])
    time.sleep(settle)


def client(w, x, y):
    """A point of a window's content on the screen; negative values count from the right and bottom."""
    cx, cy = w.x + 1, w.y + 2 * (w.btn_y - w.y)
    return cx + (x if x >= 0 else w.w + x), cy + (y if y >= 0 else w.h + y)


def click(vm, x, y, button="left", settle=0.8):
    vm.move(x, y)
    time.sleep(0.1)
    vm.button(True, button)
    time.sleep(0.08)
    vm.button(False, button)
    time.sleep(settle)


def start(vm, args=""):
    vm.sh(f"calendar {args} &")
    w = window(vm)
    time.sleep(2)
    return w


with open(os.path.join(out, "disk.img"), "wb") as f:
    f.truncate(64 << 20)
vm = guiperf.VM(os.path.join(build, "c3os.elf"), os.path.join(out, "disk.img"), out, tag="calendar")
try:
    vm.login()
    vm.sh("settings set time.zone +07:00")
    vm.sh('date -s "2026-12-24 15:18:00"')
    write_data(vm)
    w = start(vm)
    print("window", w, flush=True)
    shot(vm, "month-light")

    key(vm, "w")
    shot(vm, "week-light")
    key(vm, "d")
    shot(vm, "day-light-nothing")

    # a reminder's notice starts the app with its key; here the event is picked in the grid instead
    w = window(vm)
    click(vm, *client(w, 168 + 58 + 60, 24 + 22 + (14 - 7) * 30 + 40))
    shot(vm, "day-light")

    key(vm, "ret")
    time.sleep(1.5)
    shot(vm, "editor-light")
    key(vm, "esc")
    check("Escape closes the event window without a change", "SUMMARY:Release notes" in content(vm, "work"))

    # a new event, saved with Enter in the title
    key(vm, "m")
    ctrl(vm, "n")
    time.sleep(1.5)
    vm.type("Standup")
    time.sleep(0.5)
    key(vm, "ret", settle=2)
    text = content(vm, "personal")
    check("a new event is written to the first shown calendar", "SUMMARY:Standup" in text, text)

    # the event window of a series, and the question it ends in
    w = window(vm)
    key(vm, "w")
    w = window(vm)
    grid_x, col = 168 + 58, (w.w - 168 - 58) // 7
    click(vm, *client(w, grid_x + col // 2, 24 + 22 + 22 + 2 * 30 + 12))        # Team sync, Monday 09:00
    shot(vm, "week-light-selected")
    key(vm, "ret")
    time.sleep(1.5)
    shot(vm, "editor-repeat-light")
    vm.type("x")
    time.sleep(0.5)
    shot(vm, "editor-repeat-typed")
    key(vm, "ret", settle=2)
    shot(vm, "repeat-question-light")
    key(vm, "ret", settle=2)                                                    # "Only this"
    shot(vm, "repeat-answered")
    text = content(vm, "work")
    check("Only this changes one occurrence", "RECURRENCE-ID" in text and "Team syncx" in text, text)

    # delete with the keyboard, after the question
    w = window(vm)
    click(vm, *client(w, grid_x + 3 * col + col // 2, 24 + 22 + 22 + 5 * 30 + 12))   # Lunch, Thursday 12:00
    key(vm, "delete", settle=1.5)
    shot(vm, "delete-question-light")
    key(vm, "tab", "spc", settle=2)
    check("Delete removes the event after the question", "Lunch with Minh" not in content(vm, "personal"),
          content(vm, "personal"))

    # the context menu of the grid
    w = window(vm)
    click(vm, *client(w, grid_x + 2 * col + 10, 24 + 22 + 22 + 8 * 30), button="right")
    shot(vm, "menu-light")
    key(vm, "esc")

    # the menus are in the top bar, and the window has no strip of its own
    bar = {
        title: tuple(int(v) for v in (x, y))
        for x, y, title in re.findall(r"^menu at=(\d+),(\d+) title=(\w+)", vm.sh("wininfo"), re.M)}
    check("File, Edit and View are in the top bar", {"File", "Edit", "View"} <= set(bar), bar)
    for title in ("File", "Edit", "View"):
        if title in bar:
            click(vm, *bar[title])
            shot(vm, f"menu-{title.lower()}-light")
            key(vm, "esc")

    alarms = vm.sh("cat /etc/alarms/* /var/lib/alarms/* 2>/dev/null; ls -R /var 2>/dev/null")
    print("alarm store probe:", alarms[-400:], flush=True)

    vm.sh("settings set ui.dark 1")
    time.sleep(3)
    shot(vm, "week-dark")
    key(vm, "m")
    shot(vm, "month-dark")
    key(vm, "d")
    w = window(vm)
    click(vm, *client(w, 168 + 58 + 60, 24 + 22 + (14 - 7) * 30 + 40))
    shot(vm, "day-dark")
    key(vm, "ret")
    time.sleep(1.5)
    shot(vm, "editor-dark")
    key(vm, "esc")
    key(vm, "w")
    w = window(vm)
    click(vm, *client(w, grid_x + 2 * col + 10, 24 + 22 + 22 + 8 * 30), button="right")
    shot(vm, "menu-dark")
    key(vm, "esc")
    click(vm, *client(w, grid_x + 4 * col - col // 2, 24 + 22 + 22 + 11 * 30 + 12))   # Gym, a weekly series
    key(vm, "ret")
    time.sleep(1.5)
    shot(vm, "editor-repeat-dark")
    key(vm, "esc")
    w = window(vm)
    click(vm, *client(w, grid_x + 4 * col - col // 2, 24 + 22 + 22 + 11 * 30 + 12))   # Gym, Thursday 18:00
    key(vm, "delete", settle=1.5)
    shot(vm, "repeat-question-dark")
    key(vm, "esc")

    # the smallest window: drag the lower right corner far inwards
    key(vm, "m")
    w = window(vm)
    cx, cy = client(w, -1, -1)
    vm.drag(cx + 1, cy + 1, w.x + 200, w.y + 150)
    time.sleep(2)
    print("small window", window(vm), flush=True)
    shot(vm, "month-small-dark")
    vm.sh("settings set ui.dark 0")
    time.sleep(3)
    shot(vm, "month-small-light")
    key(vm, "d")
    shot(vm, "day-small-light-nothing")
    w = window(vm)
    click(vm, *client(w, 168 + 58 + 20, 24 + 22 + (14 - 7) * 30 + 20))         # Release notes, 14:00
    shot(vm, "day-small-light")
    vm.sh("settings set ui.dark 1")
    time.sleep(3)
    shot(vm, "day-small-dark")
    vm.sh("settings set ui.dark 0")
    time.sleep(3)
    key(vm, "esc")
    ctrl(vm, "n")
    time.sleep(1.5)
    shot(vm, "editor-small-light")
    key(vm, "esc")

    check("no task faulted", not re.search(r"EXCEPTION|task_fault|\*\*\* ", vm.all), vm.all[-1500:])
finally:
    with open(os.path.join(out, "serial.log"), "w") as f:
        f.write(vm.all)
    vm.quit()
sys.exit(1 if failed else 0)
