"""The Calendar app under the pointer: the hover and pressed fills of days, events and calendar rows, and `.ics`
files dragged from Files onto its window, updates and cancellations by `UID`, and a new event filled from a file
(docs/apps/calendar.md)."""
import time

from c3test import *

ROOT = '/root/ics'
DATA = '/root/.appdata/calendar'
# design-system.md, "Color": HOVER and LINE of the light and the dark theme
FILLS = {'light': ((0xDC, 0xD6, 0xC6), (0xC2, 0xBB, 0xA8)), 'dark': ((0x3B, 0x42, 0x52), (0x4C, 0x56, 0x6A))}


def _ics(vm, path, title, day='20261217', events=1):
    lines = ['BEGIN:VCALENDAR', 'VERSION:2.0']
    for n in range(events):
        lines += ['BEGIN:VEVENT', 'UID:%s%s@test' % (title, n or ''), 'DTSTART:%sT100000' % day, 'DTEND:%sT110000' % day,
                  'SUMMARY:%s' % title, 'END:VEVENT']
    lines.append('END:VCALENDAR')
    for line in lines:          # one at a time: the amd64 serial console loses characters of a very long line
        vm.sh('echo "%s" >> %s' % (line, path), ok=True)


def _data(vm):
    vm.sh('rm -rf %s %s; mkdir /root/.appdata; mkdir %s; mkdir %s/calendars; mkdir %s' % (ROOT, DATA, DATA, DATA, ROOT))
    vm.sh('echo "calendar = personal.ics, blue, shown, Personal" >> %s/calendar.conf' % DATA, ok=True)
    _ics(vm, DATA + '/calendars/personal.ics', 'Gym', '20261209')


def _calendar(vm):
    vm.sh('settings set time.zone +07:00')
    vm.sh('date -s "2026-12-24 15:18:00"')
    w = vm.launch('calendar', 'Calendar', timeout=30)
    vm.wait_text('Gym', w, timeout=20)
    return w


def _px(vm, point):
    time.sleep(.6)
    return tuple(vm.screendump().px(*point))


def _places(vm, w):
    """For a day, an event's line and a calendar's row: where the pointer goes, and a point of the same place
    that the pointer's picture does not cover."""
    number = vm.find_text('17', w, nth=-1)                       # the grid is drawn after the small month
    event = vm.wait_text('Gym', w)
    row = vm.wait_text('Personal', w)
    y = event.center[1]
    return {'day': ((number.x + 50, number.y + 40), (number.x + 30, number.y + 40)),
            'event': ((event.x + event.w + 4, y), (event.x - 2, y)),
            'row': ((w.x + 150, row.center[1]), (w.x + 130, row.center[1]))}


def _states(vm, w, theme):
    hover, pressed = FILLS[theme]
    away = (w.x + w.w // 2, w.y + 8)                             # the title bar
    for name, (point, seen) in _places(vm, w).items():
        vm.move(*away)
        normal = _px(vm, seen)
        vm.move(*point)
        check_eq(_px(vm, seen), hover, '%s under the pointer (%s)' % (name, theme))
        vm.screendump('hover-%s-%s' % (name, theme))
        vm.button(True)
        check_eq(_px(vm, seen), pressed, '%s held down (%s)' % (name, theme))
        vm.screendump('pressed-%s-%s' % (name, theme))
        vm.move(*away)
        check_eq(_px(vm, seen), normal, '%s after the pointer left (%s)' % (name, theme))
        vm.button(False)                                         # away from it: no click


def _lit(color, percent):
    """A solid block's own colour with white mixed in."""
    return tuple(c + (255 - c) * percent // 100 for c in color)


def _solid(vm, point, seen, name, theme):
    """A solid block keeps its colour, mixed with white under the pointer and more while held."""
    vm.move(*point[1])
    normal = _px(vm, seen)
    vm.move(*point[0])
    check_eq(_px(vm, seen), _lit(normal, 15), '%s under the pointer (%s)' % (name, theme))
    vm.screendump('hover-%s-%s' % (name, theme))
    vm.button(True)
    check_eq(_px(vm, seen), _lit(normal, 30), '%s held down (%s)' % (name, theme))
    vm.screendump('pressed-%s-%s' % (name, theme))
    vm.move(*point[1])
    vm.button(False)                                             # away from it: no click


def _week_block(vm, w, theme):
    away = (w.x + w.w // 2, w.y + 8)
    vm.key('w')
    title = vm.wait_text('Call', w)
    # the point is inside the block, left of its title
    _solid(vm, ((title.x + 20, title.y + 20), away), (title.x - 2, title.y + 9), 'week', theme)
    vm.key('m')
    vm.wait_text('Gym', w)


def _mini_month(vm, w, theme):
    """A day, today and the two arrows of the small month."""
    hover, pressed = FILLS[theme]
    away = (w.x + w.w // 2, w.y + 8)
    month = vm.wait_text('Dec 2026', w)
    day = vm.find_text('17', w, nth=0)
    today = vm.find_text('24', w, nth=0)
    y = month.center[1]
    places = {'mini-day': (day.center, (day.center[0] - 8, day.center[1])),
              'mini-back': ((month.x + 127, y), (month.x + 121, y)),
              'mini-next': ((month.x + 144, y), (month.x + 138, y))}
    for name, (point, seen) in places.items():
        vm.move(*away)
        normal = _px(vm, seen)
        vm.move(*point)
        check_eq(_px(vm, seen), hover, '%s under the pointer (%s)' % (name, theme))
        vm.screendump('hover-%s-%s' % (name, theme))
        vm.button(True)
        check_eq(_px(vm, seen), pressed, '%s held down (%s)' % (name, theme))
        vm.move(*away)
        check_eq(_px(vm, seen), normal, '%s after the pointer left (%s)' % (name, theme))
        vm.button(False)
    _solid(vm, (today.center, away), (today.center[0] - 8, today.center[1]), 'mini-today', theme)


def test_calendar_shows_hover_and_pressed(vm):
    time.sleep(3)
    _data(vm)
    _ics(vm, DATA + '/calendars/personal.ics', 'Call', '20261224')
    w = _calendar(vm)
    check(vm.find_text('Import', w) is None and vm.find_text('Export', w) is None, "buttons in the sidebar")
    vm.screendump('sidebar-light')
    _states(vm, w, 'light')
    _week_block(vm, w, 'light')
    vm.sh('settings set ui.dark 1')
    time.sleep(3)
    vm.screendump('sidebar-dark')
    _states(vm, w, 'dark')
    _week_block(vm, w, 'dark')
    vm.sh('settings set ui.dark 0')
    vm.close_all_windows()


def test_calendar_small_month_shows_hover_and_pressed(vm):
    _data(vm)
    w = _calendar(vm)
    _mini_month(vm, w, 'light')
    vm.sh('settings set ui.dark 1')
    time.sleep(3)
    _mini_month(vm, w, 'dark')
    vm.sh('settings set ui.dark 0')
    vm.close_all_windows()


def _beside(vm):
    """Calendar, and Files moved down and to the right so that a part of Calendar shows."""
    c = _calendar(vm)
    w = vm.launch('explorer %s' % ROOT, 'Files', timeout=30)
    vm.wait_text('notes.txt', w, timeout=20)
    vm.drag(w.x + w.w // 2, w.y + 10, w.x + w.w // 2 + 260, w.y + 190, steps=8)
    w = vm.window(pid=w.pid)
    c = vm.window(pid=c.pid)
    return c, w, (c.x + 90, c.y + c.top + 260)


def _shift(vm, down):
    vm.qmp_cmd('input-send-event', events=[{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': 'shift'}}}])


def _drag(vm, w, names, target, shot=None):
    vm.click(*vm.wait_text(names[0], w).center)
    _shift(vm, True)
    for name in names[1:]:
        vm.click(*vm.wait_text(name, w).center)
    _shift(vm, False)
    sx, sy = vm.wait_text(names[0], w).center
    vm.move(sx, sy)
    vm.button(True)
    for i in range(1, 9):
        vm.move(sx + (target[0] - sx) * i // 8, sy + (target[1] - sy) * i // 8)
    time.sleep(.5)
    if shot:
        for theme, dark in (('light', 0), ('dark', 1)):
            vm.sh('settings set ui.dark %d' % dark)
            time.sleep(2)
            vm.move(target[0] + 1, target[1])
            vm.screendump('%s-%s' % (shot, theme))
        vm.sh('settings set ui.dark 0')
        time.sleep(2)
        vm.move(*target)
    vm.button(False)
    time.sleep(1)


def _calendars(vm):
    return vm.sh('cat %s/calendar.conf' % DATA)[1]


def test_ics_files_dragged_onto_calendar_are_imported_after_a_question(vm):
    _data(vm)
    vm.sh('printf x > %s/notes.txt' % ROOT, ok=True)
    for name in ('good', 'one', 'two'):
        _ics(vm, '%s/%s.ics' % (ROOT, name), name, events=2 if name == 'two' else 1)
    c, w, target = _beside(vm)

    _drag(vm, w, ['notes.txt'], target)
    check(vm.find_text('Import', exact=False) is None, "a question for a text file")
    _drag(vm, w, ['good.ics', 'notes.txt'], target)
    check(vm.find_text('Import', exact=False) is None, "a question when one of the items does not fit")

    _drag(vm, w, ['good.ics'], target, shot='drop')
    vm.wait_text('Add "good"?', timeout=10)
    check('SUMMARY:good' not in _stored(vm), "added before the answer")
    for theme, dark in (('light', 0), ('dark', 1)):
        vm.sh('settings set ui.dark %d' % dark)
        time.sleep(2)
        vm.screendump('import-confirm-%s' % theme)
    vm.sh('settings set ui.dark 0')
    time.sleep(2)
    vm.click_text('Add', nth=-1)
    wait_for(lambda: 'SUMMARY:good' in _stored(vm), 8, what="the dropped event to go into Personal")
    vm.close_all_windows()

    c, w, target = _beside(vm)
    _drag(vm, w, ['one.ics', 'two.ics'], target)
    vm.wait_text('Add "one"?', timeout=10)
    vm.click_text('Cancel', nth=-1)
    vm.wait_text('Import "two.ics"?', timeout=10)
    time.sleep(.6)
    vm.click_text('Import', nth=-1)
    wait_for(lambda: 'two.ics' in _calendars(vm), 8, what="the second file to be imported")
    check('SUMMARY:one' not in _stored(vm), "the file that was cancelled was taken in")
    vm.close_all_windows()


def _file(vm, name, uid, title, extra=(), method=None):
    """An .ics file with one event on 17 December."""
    path = '%s/%s.ics' % (ROOT, name)
    lines = ['BEGIN:VCALENDAR', 'VERSION:2.0'] + (['METHOD:%s' % method] if method else []) + [
        'BEGIN:VEVENT', 'UID:%s' % uid, 'DTSTART:20261217T100000', 'DTEND:20261217T110000', 'SUMMARY:%s' % title,
        *extra, 'END:VEVENT', 'END:VCALENDAR']
    for line in lines:
        vm.sh('echo "%s" >> %s' % (line, path), ok=True)
    return path


def _stored(vm):
    return vm.sh('cat %s/calendars/personal.ics' % DATA)[1]


def _themes(vm, name):
    for theme, dark in (('light', 0), ('dark', 1)):
        vm.sh('settings set ui.dark %d' % dark)
        time.sleep(2)
        vm.screendump('%s-%s' % (name, theme))
    vm.sh('settings set ui.dark 0')
    time.sleep(2)


def _open(vm, name):
    """Calendar started afresh with a file as its argument."""
    vm.close_all_windows()
    return vm.launch('calendar %s/%s.ics' % (ROOT, name), 'Calendar', timeout=30)


def test_calendar_updates_by_uid_and_asks_before_it_removes(vm):
    _data(vm)
    _file(vm, 'move', 'Gym@test', 'Swim', ['SEQUENCE:1', 'ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org'])
    _file(vm, 'old', 'Gym@test', 'Before', ['SEQUENCE:0'])
    _file(vm, 'cancel', 'Gym@test', 'Swim', ['SEQUENCE:2'], method='CANCEL')
    _calendar(vm)                                                # sets the clock and the zone
    w = _open(vm, 'move')
    vm.wait_text('1 event updated', w, timeout=10)
    check(vm.find_text('Import', exact=False) is None, "a question for a stored event")
    text = _stored(vm)
    check(text.count('UID:Gym@test') == 1 and 'SUMMARY:Swim' in text, text)
    check('ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@example.org' in text, text)
    vm.screendump('updated-light')
    w = _open(vm, 'old')
    vm.wait_text('A newer version is already in the calendar', w, timeout=10)
    check('SUMMARY:Swim' in _stored(vm), "an older version was taken")
    _open(vm, 'cancel')
    vm.wait_text('Remove this event?', timeout=10)
    vm.wait_text('Keep')
    _themes(vm, 'remove')
    check('UID:Gym@test' in _stored(vm), "removed before the answer")
    vm.click_text('Remove', nth=-1)
    wait_for(lambda: 'UID:Gym@test' not in _stored(vm), 8, what="the cancelled event to go")
    vm.close_all_windows()


def test_calendar_fills_a_new_event_from_a_file(vm):
    _data(vm)
    path = '%s/new.ics' % ROOT
    for line in ('BEGIN:VCALENDAR', 'BEGIN:VEVENT', 'SUMMARY:Call Ann', 'DESCRIPTION:About the plan', 'END:VEVENT',
                 'END:VCALENDAR'):
        vm.sh('echo "%s" >> %s' % (line, path), ok=True)
    _calendar(vm)                                                # sets the clock and the zone
    vm.close_all_windows()
    vm.sh('calendar --add %s &' % path)
    editor = vm.wait_window('New event', timeout=10)
    vm.wait_text('Call Ann', editor)
    vm.wait_text('16:00', editor)                               # the next whole hour after 15:18
    _themes(vm, 'new-event')
    behind = vm.window(title='Calendar')                        # its sidebar is drawn, not left blank
    check(tuple(vm.screendump().px(behind.x + 30, behind.y + behind.top + 300)) != (255, 255, 255),
          "the window behind the event window is blank")
    check('Call Ann' not in _stored(vm), "stored before Save")
    vm.close_all_windows()
