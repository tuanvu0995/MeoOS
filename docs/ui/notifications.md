# Notifications

An app or the system posts a short notification: a title, one body line and a kind (info, success,
warning, error). The display server shows it as
a small toast under the top bar for 4 seconds and keeps the last 32 in a history panel behind the bell in the
top bar. The code is `gui/notify.c` (store and drawing) and `sdk/include/notify.h`.

## For app authors

Rust (`sdk/rust/meokit/src/notify.rs`):

```rust
use meokit::notify::{notify, notify_kind, Kind, NotifyError};

match notify("Saved", "notes.txt was written") {                    // an info notification
    Ok(()) => {}
    Err(NotifyError::Muted) | Err(NotifyError::RateLimited) => {}   // the user or the system said no; carry on
    Err(_) => {}
}
let _ = notify_kind(Kind::Error, "Save failed", "The disk is full");
```

C (kernel and services; a C program in a process of its own has `notify_post_n`, which takes the kind and the
lengths of both texts):

```c
#include "notify.h"
notify_post("Saved", "notes.txt was written");        /* info, shown under the calling app's name */
notify_post_kind(NOTIFY_ERROR, "Save failed", "The disk is full");
notify_system("Clock", "Time set from the network");  /* info, shown as "system" */
notify_system_kind(NOTIFY_WARNING, "Disk", "The data partition is almost full");
```

### Kind

| Kind | C | Rust | Strip | Use for |
|---|---|---|---|---|
| info (default) | `NOTIFY_INFO` | `Kind::Info` | teal | something happened |
| success | `NOTIFY_SUCCESS` | `Kind::Success` | green | a task the user started has finished well |
| warning | `NOTIFY_WARNING` | `Kind::Warning` | yellow | something needs attention soon |
| error | `NOTIFY_ERROR` | `Kind::Error` | red | something failed |

The kind only picks the color of the strip at the left of the notification. It is stored with the
notification (`struct notify_item.kind`, one byte), so the history panel shows it too. `notify_post`,
`notify_system` and Rust's `notify` post info; a value outside the enum counts as info. Mute, Do Not Disturb
and the rate limit treat every kind the same.

An app in a process of its own posts through the system call `C3_notify_post(title, title_len, body, body_len,
kind)`. The kernel copies the texts with its user-copy functions and checks the kind again.

An app cannot choose the name it posts under: see [Identity](#identity).
`notify_post_as(app, system, kind, ...)` exists for trusted callers: the system call handler and the shell. The
call copies the text and returns at once; it never waits for the display server and may be called before the
display is up. It must not be called from an interrupt handler.

Try it: `notifydemo` (a window with one button per kind), `notifydemo [kind] "Title" "Body"`, `notifydemo --muted`,
or the shell command `notify send [-k kind] <title> [body] | as <app> [-k kind] <title> [body] | list | clear |
mute <app> | unmute <app>`, where kind is `info`, `success`, `warning` or `error`. `notify list` prints the
kind of each entry.

In that command an installed app is written `app:<id>`, a part of the system by its bare name.

## Notifications with actions

`notify_post_ex()` is for kernel code that needs an answer or a notification that stays: the alarm table. There
is no system call and no Rust call for it.

```c
static void answered(uint32_t id, int action, void *ctx) { /* record it, wake a task */ }

struct notify_req r = { .app = "clock", .system = true, .flags = NOTIFY_F_STICKY | NOTIFY_F_ALARM,
                        .title = "Wake up", .body = "07:00", .action = { "Snooze", "Stop" },
                        .open_args = "--alarm a1", .on_action = answered };
uint32_t id;
int res = notify_post_ex(&r, &id);
...
notify_close(id);                       /* nobody answered: take it away */
```

`system` is what the kernel knows about the program the entry belongs to (`struct proc.is_system`, or the
alarm table's origin), never something the program said. All strings are copied. The post also goes into the
history like any other; the history keeps neither the buttons nor `open_args`. Until it is answered, closed or
timed out the entry is **live**.

| Flag | Effect |
|---|---|
| none | stays for 4 seconds, counted from the moment it is on screen; rate limited; under Do Not Disturb only the history gets it (`*id_out` is 0) |
| `NOTIFY_F_STICKY` | stays until it is answered or closed; not rate limited; under Do Not Disturb it waits and appears when that is switched off |
| `NOTIFY_F_ALARM` | shown even under Do Not Disturb, with the sound |

| Result | Meaning | The caller |
|---|---|---|
| `NOTIFY_OK` | accepted | |
| `NOTIFY_MUTED` | the user muted the app; nothing is kept, not even in the history | does not retry |
| `NOTIFY_FULL` | 8 entries are live, or an entry without `NOTIFY_F_STICKY` is over the rate limit | tries again later |
| `NOTIFY_INVAL` | bad app name, no title, unknown flag, a label that is empty, longer than 15 bytes or has control characters, a second label without a first, or bad `open_args` | is wrong |

**On screen**: up to 3 live entries are stacked under the bar, the oldest on top; up to 5 more wait and move up
in order as places become free. An ordinary toast appears below the stack and keeps working as before. While
the history panel is open the stack stands to the left of it. *Clear all* does not touch live entries, and
neither does muting an app whose entry is already live.

**Answers** (main mouse button):

| Press | `action` | Then |
|---|---|---|
| first or second button | 0 or 1 | the entry closes |
| above the button row | `NOTIFY_ACT_OPEN` (2) | the entry closes; with `open_args` the app is started after `on_action` returned |
| in the button row beside the buttons, or another mouse button | none | nothing: a near miss is not an answer |

**Starting the app** goes through `win_launch()`, as from the Start menu: an app with [one
instance](../apps/apps.md#one-instance) that is already running comes to the front and gets the arguments, and no second
copy starts. `open_args` is at most 47 bytes, words of `a-z`, `0-9` and `-` with one space between
them, because it becomes part of a command line that the shell splits. A system entry runs `<app> <open_args>`,
so `app` must be the name of a program. An installed app is started as
`/data/apps/<id>/app.elf <open_args>`: its id can then never select a shell command or a system program, and
nothing runs if the package is gone. `win_launch()` recognizes that path as a launch of the app `<id>`. An app
that reads no open request (`win_take_open`) only comes forward; its arguments are dropped.

`on_action` runs in the display server's task, at most once per entry, after the entry has left the queue:
a press (on a card, or [from the lock screen](#alarms-on-the-lock-screen)) and a `notify_close()` from another task both try to take the entry out, and only one succeeds. When
`notify_close()` returns false the entry was gone already, and its `on_action` has run **or is just about to**,
so `ctx` must point to memory that stays valid. `notify_close()` and a timeout never call `on_action`.

Rules for `on_action`: no notification lock is held, but the display server's own lock is (all pointer input is
handled under it). Be short, record the answer and wake a task; do not wait for a task that may be inside a
`win_*` call. Calling `notify_close()` is allowed, posting is not.

**Login, lock and system prompts**: live entries are on screen only while `session_state()` is `SESSION_ACTIVE`
and no prompt of the system dims the screen (`gui_trusted_prompt_showing()`); otherwise they stay
queued, and the time of an entry without `NOTIFY_F_STICKY` starts when it is first on screen. The lock screen
does not show them yet (**Planned**; the calls it needs exist, see below). Log out drops them, without `on_action`, together with the history
(`notify_session_end()`).

### Alarms on the lock screen

Two calls in `sdk/include/notify.h` let a lock screen show a ringing alarm and answer it. They are for kernel code
only: there is no system call and no Rust call, so no program can reach them. The lock screen uses them
([login-lock.md](login-lock.md#ringing-alarms)).

```c
int  notify_alarms(struct notify_alarm *out, int max);
bool notify_alarm_press(uint32_t id, int button);
```

Both see the live entries with `NOTIFY_F_ALARM` and nothing else. Ordinary notifications, live entries without
the flag and the history cannot be read or answered through them.

**`notify_alarms`** copies up to `max` alarm entries and returns their number: the `id`, the pair `app` and
`system` (the sender, see [Identity](#identity)), `title`, `body` and the two button labels (`""` = no button).
The order is the oldest first, which is the order of the stack on screen (the oldest on top). Entries still
waiting for a place in the stack are included; `NOTIFY_LIVE_MAX` (8) elements hold everything. The array is
about 1.7 KB at that size: keep it in static memory, not on a kernel stack. Any task may call it, it takes no
lock that a caller could hold and it never waits. It does not count as being on screen, so it does not start the
4 seconds of an entry without `NOTIFY_F_STICKY`.

The list changes when an alarm rings, is answered or is closed by its owner. A lock screen reads it again when it
redraws; `notify_tick()` is not a signal for it, as the overlay does not change while the screen is locked.

**`notify_alarm_press`** is a press on button 0 or 1: the entry leaves the queue, then `on_action(id, button,
ctx)` runs in the calling task before the call returns. It is the same race rule as for a card: of a press and a
`notify_close()` only one gets the entry, so `on_action` runs at most once. It returns false and does nothing for
an id that is gone, an entry without `NOTIFY_F_ALARM` and a button the entry does not have. It is never a click
on the notification itself: `open_args` is ignored and no app is started. The unread mark of the bell does not
change.

**Threading**: `on_action` is written to run in the display server's task with that server's lock held, so call
`notify_alarm_press` from there (lock screen input is handled there). No notification lock is held during the
callback and the call itself never waits; `gui_lock` is recursive, so a caller that holds it already is fine. A
caller should hold no other lock: `on_action` may wake a task that needs it.

## Identity

Who posted is the pair **(system flag, name)**, in `struct notify_item` as `system` and `app`:

| Poster | `system` | `app` | Shown as |
|---|---|---|---|
| The kernel, a service | 1 | `system` (`notify_system`) or the task name | `system` |
| A program of the system image | 1 | its name | `files` |
| An installed app, or a program run by its path | 0 | its app id | `app:files` |

For a process both parts come from `struct proc` (`is_system`, `app_id`), which the loader derives from where
the program was loaded; neither its task name nor anything the program says counts. The flag is needed because
the name is not enough: nothing in the loader stops an installed app from having the id `system`, an id cut to
the length of a name could equal a system name, and a system update can bring a program with the id of an app that is
already installed. Refusing a list of reserved names would miss the last two cases.

Everything that uses the name uses the pair: history, rate limit, mute switch and its settings key, the mute
query, the history panel, `notify list` and System Settings. An installed app therefore never shares a switch,
a rate limit or a label with a part of the system. The mark `app:` stands in front, so cutting a long name does
not remove it, and `:` is not allowed in names, so no system name can look like it.

`tools/sandbox-qemu-test.py` installs an app with the id `system` and checks all of this.

## Limits

| What | Limit | When exceeded |
|---|---|---|
| App name | 31 bytes (`NOTIFY_APP_MAX` with the final 0), a full app id | `notify_post_as` refuses it (`NOTIFY_EMPTY`), `notify_post_ex` with `NOTIFY_INVAL` |
| App name that can be muted | 19 bytes today, see [Mute](#mute) | `notify_set_muted` returns -1 |
| Title | 47 bytes of UTF-8 | cut at a character boundary |
| Body | 95 bytes, one line | cut; control characters and line breaks become spaces (title too) |
| Text wider than the toast | 280 px wide (36 characters of body text) | clipped |
| Rate | 3 notifications per app in 5 seconds | the rest are dropped (`NOTIFY_LIMITED`) |
| Notifications with actions | 3 on screen and 5 waiting | `NOTIFY_FULL` |
| History | last 32 | the oldest is overwritten |
| Rate limiter | 8 apps tracked | the least recently seen app's slot is reused |

Everything is in fixed arrays (about 11 KB, a third of it for notifications with actions); nothing is allocated.
A new ordinary notification replaces the ordinary toast on screen and restarts its 4 seconds.

## What the user sees

* **Toast**: top right, under the bar: the strip in the color of the kind, the bold title with the time at its
  right, the body line below in the dim text color. A click on it dismisses it.
* **Sender line**: a notification of an installed app has a third line, `app:<id>`, in the small dim face below
  the body, on the toast and in the history. It is never shortened. The system's notifications have no such line
  and name no sender. A title or body cannot imitate the line, because both are single lines.
* **Bell** in the top bar: an icon cell. It takes the hover color under the pointer. A red dot inside its top
  right corner means there are unread notifications (see below). A click opens the history panel and closes any
  other top bar popup; while the panel is open the cell is filled pink (`UI_DS_PINK`). A click on the bell again
  or anywhere else closes the panel. A click outside the panel is used up, like with a menu, except on the top
  bar: there it still reaches the bar, so one click goes from the panel to another bar popup.
* **History panel**: hangs from the bar with its right edge on the right edge of the bell cell. A header
  "Notifications" with a gear button (opens System Settings on Notifications) and *Clear all*, then one row per
  notification, newest first, six rows visible; the mouse wheel scrolls (a scroll bar shows the position).
  *Clear all* empties the history and is hidden while the history is empty, which reads "No notifications".
  [A click on a row](#a-click-on-a-history-row) opens the app that sent it.
  While the panel is open no toast is shown; new notifications appear in the list. The panel has no mute
  buttons: muting is done in System Settings or with the `notify` command.
* **System Settings > Notifications** (`prefs Notifications`): the *Do not disturb* switch and one switch per
  app under *Allow notifications from*. See [Settings page](#settings-page).

### A click on a history row

A toast is gone after 4 seconds; its row stays. A click on it with the main button closes the panel and opens
the sender's app, or brings the running one forward (see **Starting the app** above).

| Sender of the row | A click |
|---|---|
| An installed app (`app:<id>`) | opens `/data/apps/<id>/app.elf`; nothing opens if the package is gone |
| A program of the system image | opens it by its name |
| Anything else of the system: the kernel, a task, a shell command | nothing, the panel stays |

The history keeps no buttons, no `open_args` and no callback, so a row only opens the app, without arguments:
it never runs `on_action`, also while the entry is still live. A ringing alarm is answered on its card, which
stands beside the panel. Rows have no hover color.

The time is "now" during the first minute, then the time of day the notification was posted (12 or 24 hours as
`menubar.clock24` says), or its age ("5m", "2h") while the clock is not set.

**Unread** means: posted after the user last looked. Looking is opening or closing the panel with the bell,
receiving a notification while the panel is open, or dismissing a toast with a click. A toast that hides by
itself leaves its notification unread. *Clear all* (an empty history) also removes the dot. This is one
counter in the display server (`read_seq` in `gui/notify.c`); it is not saved, so after a restart nothing is
unread.

## Look

The look follows [design-system.md](design-system.md), section 8 "Notification", "Push button", "Top bar" and
"Scroll bar": flat, square boxes in the fill of the top bar with a 1 px border, the kind strip inside the left
border over the full height of an entry, 1 px lines between rows. No shadow, no gradient, no animation, no close
mark and no helper text. Theme colors follow `ui.dark`; the accents (kind strip, unread dot, open bell) are the
same in both themes and do not follow `ui.accent`.

Every size and color in the overlay half of `gui/notify.c` is a design token (`UI_DS_*`) of
`sdk/include/uitheme.h`, used by name; colors go through `col()`. Icons come from `sdk/include/icons.h`.

| What | Token (value) |
|---|---|
| Toast width, distance from the bar and the screen edge | `UI_DS_NOTIFY_W` (280), `UI_DS_NOTIFY_EDGE` (8) |
| Panel width, header, row | `UI_DS_NOTIFY_PANEL_W` (288), `UI_DS_NOTIFY_HEAD_H` (32), `UI_DS_NOTIFY_ROW_H` (48) |
| Border, dividers, button outline | `UI_DS_BORDER` (1) |
| Kind strip width | `UI_DS_NOTIFY_STRIP` (4) |
| Padding of the toast above and below, left and right | `UI_DS_SP2` (4), `UI_DS_SP4` (8) |
| Push buttons | `UI_DS_CTRL_H` (20), `UI_DS_BTN_PAD` (10), `UI_DS_ICON_BTN_W` (22), `UI_DS_CTRL_GAP` (4), `UI_DS_RADIUS` (4) |
| Empty row | `UI_DS_ROW_H` (24) |
| Scroll bar of the panel | `UI_DS_SCROLL_W` (8), `UI_DS_SCROLL_THUMB` (6) |
| Unread dot: diameter, distance from the top and the right edge of the bell cell | `UI_DS_BAR_DOT` (6), `UI_DS_SP2` (4) |
| Fill | `UI_DS_*_BAR_BG` |
| Title, dim text (body, sender, time), lines | `UI_DS_*_TEXT`, `UI_DS_*_DIM`, `UI_DS_*_LINE` |
| Button fill, button and bell under the pointer | `UI_DS_*_SURFACE`, `UI_DS_*_HOVER` |
| Kind strip: info, success, warning, error | `UI_DS_TEAL`, `UI_DS_GREEN`, `UI_DS_YELLOW`, `UI_DS_RED` |
| Open bell | `UI_DS_PINK` with `UI_DS_*_ON_ACCENT` |

Text: the title is the bold face in `TEXT`, the body the body face in `DIM`, the time and the sender the small
face in `DIM`. A toast is 50 px high (border, 4 px, title line 20, body line 20, 4 px, border), a row of the
panel 48 px with its line; the sender line adds 18 px to either. The panel header uses the body face, not bold.

A notification with actions is the toast with a row of push buttons under the text: right-aligned, the second
button at the right, `UI_DS_CTRL_GAP` (4) between them and `UI_DS_SP2` (4) below the text. The last button
present, the second or a lone first one, is the default button (fill `UI_DS_PINK`, under the pointer
`UI_DS_*_DEFAULT_HOVER`, no outline, label `ON_ACCENT`); the other is a normal button. This is drawing only: a
lone button still answers with `action` 0. The kind strip runs over the full height. A box is 74 px high with
buttons (92 with a sender line); boxes are `UI_DS_NOTIFY_EDGE` (8) apart.

**Planned**: the pressed state of the buttons. The display server gives the overlay no release of the button,
and a button acts on the press.

## Sound

In a build with `AUDIO=1` a stored notification also plays a short two-note sound. It stays silent under Do Not
Disturb, for a muted app, and with the setting `sound.alert.notifications` off; its level is
`sound.alert.volume`. The whole system plays at most one per second, so a burst is one sound. A default build
has no sound. Details: [audio-design.md](../system/audio-design.md#alert-tones-audiotonec).

## Mute

Mute is stored in the settings registry (see [settings.md](../system/settings.md)) as `notify.mute.<name>` = 1 for the
system's own posters and `notify.mute:<id>` = 1 for installed apps (`notify_mute_key`), so it is saved with the
other settings. The two keys have the same length. A muted app's notifications are dropped (not shown and not kept in the
history); `notify()` returns `Muted`. Any settings UI can list and change these keys directly, or call
`notify_muted(app, system)` / `notify_set_muted(app, system, on)` (Rust: `notify::is_muted`, `notify::set_muted`
with a `Poster`). An installed app may only ask about itself: `notify_muted("", false)` (Rust:
`notify::is_self_muted`) answers for the caller, whoever it is. From the shell: `notify mute editor`,
`notify mute app:notes`, `settings set notify.mute.editor 0`.

The settings registry takes keys of up to 31 bytes (`struct entry.key` in `kernel/settings.c`), and
`notify.mute.` uses 12 of them, so an app name of 20 to 31 characters cannot be muted yet: the registry
refuses the key, `notify_set_muted` returns -1 and the switch stays as it was. The key is never shortened, so
no other app is muted by mistake. The buffers here (`NOTIFY_KEY_MAX`) already hold the longest key; only the
registry's limit has to grow.

## Do Not Disturb

`notify.dnd` = 1 (a bool in the settings registry, `NOTIFY_DND_KEY` in `sdk/include/notify.h`) stops toasts
and the notification sound. Nothing else changes: notifications are still stored, the bell still lights up
and the history panel lists them, and `notify()` still returns `Ok`. The key is read when a notification
arrives, so switching it takes effect with the next one. From the shell: `settings set notify.dnd 1`.

## Settings page

The Notifications page of System Settings (`rust/c3apps/src/apps/prefs.rs`) is a thin view over the settings
keys; it keeps no state of its own.

| Control | Reads and writes |
|---|---|
| Do not disturb | `notify.dnd` through `settings::get_bool` / `set_bool` |
| One switch per app (on = allowed) | `notify.mute.<name>` or `notify.mute:<id>` through `notify::is_muted` / `notify::set_muted` |

The app list is `notify::known_apps()`: every app in the history plus every app that has a `notify.mute.*`
or `notify.mute:*` key, sorted by name; an installed app is labelled `app:<id>`. There is no registry of installed apps yet, so an app that has never posted and was never
muted is not listed. The page shows the first 7 apps and a count of the rest ("and 3 more"); the others can be switched from
`notify mute <app>`.

The page is rebuilt on every frame of the toolkit (on each event and every half second), so a mute changed in
the history panel or from the shell shows up within half a second. This depends on `win_wait(id, &ev, 0)`
being a poll that returns at once: the toolkit calls it after every pointer move.

## Settings keys

| Key | Type | Default | Meaning |
|---|---|---|---|
| `notify.mute.<app>` | bool | absent (not muted) | 1: drop this app's notifications |
| `notify.dnd` | bool | 0 | 1: no toasts and no sound; notifications still go to the history |

All are saved with the other settings and are removed by *Reset all settings*.

## Drawing cost

The bell, the toast and the panel are a layer above the composed scene, under the mouse pointer. The display
server paints the layer over the scene just before pixels go to the display and takes it off again (see
[compositor-perf.md](../graphics/compositor-perf.md)). Showing, replacing or hiding a toast presents its old and new
rectangle: nothing is composed. When nothing changes, the display server's loop only compares one counter
(`notify_tick`).

## Tests

* `make -C tests/host`: the request rules, the text rules, the queue, Do Not Disturb, the timeout and the
  alarm calls of the lock screen
  (`tests/host/notify_test.c`, `gui/notify_core.c`).
* `tests/run.sh notif`: the toast, the panel and the clicks on its rows (`16_notifications.py`), and notifications with actions with real
  pointer input (`24_notify_actions.py`). Since no program can post them, a `TEST=1` image has the command
  `notifytest` (`gui/test_hooks.c`).

## Hook points

Display server (`gui/compositor.c`; over the login and lock screen `show` leaves the overlay out):

| Where | Call | Why |
|---|---|---|
| end of `draw_bar` | `notify_set_bell(x, y, w, h)` | the slot the bar reserves for the bell (left of the CPU block); `notify.c` paints the bell itself |
| `overlay_areas` (bar redrawn, or the overlay changed) | `notify_layout(rects)` | lays the overlay out and returns the rectangles it covers (at most `NOTIFY_OVERLAY_RECTS`) |
| `show` | `notify_draw(&scene)` | paints it, clipped to the area of the frame that lies under it |
| `pointer_button`, first thing on a press | `notify_press(mx, my, button)` | bell, toast and panel clicks |
| wheel event | `notify_scroll(mx, my, lines)` | scroll the panel |
| pointer move | `notify_hover(mx, my)` | hover of the bell cell, the panel buttons and the scroll thumb; true: repaint the overlay |
| main loop | `notify_tick(millis())` | true when the overlay changed: its old and new rectangles are presented |

Nothing in the overlay is drawn anywhere else, and `notify_draw` must not draw outside the rectangles
`notify_layout` returned: only those are saved and restored (the clip it is given enforces this).

Sandbox: the Notifications permission of an installed app is checked at the system call, by the class
`PERM_NOTIFY` of `C3_notify_post` (`proc/sys_c3.c`), before anything of the post is read. The call fails with
`-EACCES`, which the C library (`sdk/user/lib/win.c`) turns into `NOTIFY_DENIED`, so the program sees the same answer
as for any other refused post (`NotifyError::Denied` in Rust). `notify_allowed(app)`
in `notify.c` is asked for posts of kernel tasks only and returns true.

Bar popups: when `notify_press` returns true the display server closes its own popup (`pop.kind = P_NONE`),
so the panel and a bar popup are never open together. In the other direction `notify_press` closes the panel
itself and returns false for a click on the top bar, so the bar handles that click as usual.
