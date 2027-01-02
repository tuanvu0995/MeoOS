# Text input

How a key press becomes text in an app, what every text field can do, the system clipboard, and where an
input method for another language plugs in. Everything here lives in shared code, so an app gets it by
using the c3ui text widgets; no app implements editing keys itself.

```
 virtio keyboard ─► drivers/vinput.c ─► gui/compositor.c ──────────────────────────────► focused window
   (evdev codes)                         1. modifiers, Caps Lock, Num Lock, key repeat     WIN_EV_KEY / WIN_EV_CHAR
                                         2. drivers/keymap.c      code -> key + text            │
                                         3. gui/inputmethod.c     input method (English: none)  ▼
                                                                                 sdk/rust/meokit/src/ui.rs (c3ui)
                                                                                 text_input / password_input / text_area
                                                                                        │
                                                                                 sdk/rust/meokit/src/textmodel.rs
                                                                                 caret, selection, words, undo, clipboard keys
```

## 1. Keys

`drivers/keymap.c` (`include/keymap.h`) is the US layout, a pure function from an evdev key code and the
modifier state to a *key* and the *text* it types:

- All letters, digits and symbols with and without Shift. Caps Lock swaps the case of letters only and
  Shift swaps it back. Left and right Shift, Ctrl and Alt are tracked separately, so releasing one of a
  pair does not release the other.
- Tab, Enter, Backspace, Delete, Escape, Insert, arrows, Home, End, Page Up, Page Down, F1-F12.
- Numpad: digits and `.` with Num Lock on (the default), caret movement with it off; `/ * - +` and Enter always.
- While Ctrl or Alt is held a key types no text: it is a shortcut.

A window receives (`sdk/include/win.h`):

| Event | When | Fields |
|---|---|---|
| `WIN_EV_CHAR` | a key that types text is pressed (or repeats) | `ch` = Unicode code point |
| `WIN_EV_KEY` | a special key, or any key with Ctrl or Alt; press, repeat and release | `key` = `WK_*` or the key's unshifted ASCII character (`'c'` for Ctrl+C and Ctrl+Shift+C), `mods`, `down` |

So raw keys with their modifiers always reach the app; the display server takes no shortcut for itself.

### Global shortcuts

The shortcuts that belong to the system and not to an app are one table, `gui/hotkeys.c` (`include/hotkeys.h`).
The display server asks it (`hotkey_match()` in `key_event()`, `gui/compositor.c`) on every key that goes down,
before an open popup, the input method or a window sees the key.

**Leader** is the system's own modifier, as Cmd is on a Mac: the logo key (Cmd or Win), left or right.
System Settings > Keyboard can give the job to Alt instead (`keyboard.leader_alt`); then the two keys change
places (`keymap_swap_leader()`, `drivers/keymap.c`), so the logo key types as Alt, and a change drops the
modifiers that are held. On screen the key is shown as the paw icon (`leader`, `sdk/include/icons.h`).

| Keys | Shortcut | State |
|---|---|---|
| Leader alone, pressed and let go | open or close the Start menu | done |
| Leader+L, Ctrl+Alt+L | lock the screen | done |
| Ctrl+Alt+Backspace | log out | done |
| Leader+Enter | open Terminal | done |
| Leader+W | ask the focused window to close. In a window with tabs in its title bar whose File menu has "Close tab" on Leader+W, the key is the app's | done |
| Leader+Shift+W | close that window (only beside "Close tab"; elsewhere the app's) | done |
| Leader+Q | ask every window of the focused app to close | done |
| Leader+Tab, Leader+Shift+Tab; Ctrl+Alt+Tab the same | the [window switcher](window-switcher.md), forwards or backwards | done |
| Leader+1 ... Leader+9 | the app in that place of the dock: started, raised, minimised or listed, as a click ([dock.md](dock.md)) | done |
| Leader+Ctrl+Left, Right | the left or right half of the screen (a resizable window) | done |
| Leader+Ctrl+Up, Down | maximise, restore (also from a half) | done |
| Leader+Shift+D | show the desktop: every window that the dock can bring back is minimised | done |
| Leader+M | minimise the focused window | done |
| Leader+N | a new window of the focused app, where its menu in the dock offers one and the app has no Ctrl+N of its own | done |
| F10 | open the first menu of the top bar (Terminal keeps the key) | done |
| Leader+drag, left button | move a window from any point of it | done |
| Leader+drag, right button | resize a window by the corner nearest the pointer | done |
| Leader+Space, Ctrl+Alt+Space | open or close [quick search](search.md) | done |
| Leader+Shift+V, Ctrl+Alt+V | clipboard history | done ("Clipboard history" below) |
| Leader+Shift+3, 4, 5 | screen capture | **Planned** |
| Leader+Ctrl+F, Leader alone in full screen | enter and leave full screen | **Planned** |

The Ctrl+Alt forms are for hosts that keep the logo key for themselves when the system runs in a virtual
machine. The window shortcuts (Enter, W, Q, M, digits, Ctrl+arrows, Shift+D) want exactly the modifiers shown,
do not repeat while the key is held, and do nothing while a question of the system is on the screen. While the
login or lock screen is up the table answers "ignored" for each of its shortcuts, and the key is dropped. While
the [window switcher](window-switcher.md) is open it takes every key, and only the lock and log out act past it.

#### Other keys for a shortcut

System Settings > Keyboard > Shortcuts gives an action other keys: choose its keys in the list, then press the new
ones. Esc leaves it as it was, Backspace leaves the action with none, and **Restore defaults** brings every key
back. A new shortcut holds the Leader key. Refused: Leader with A, Z, X, C or V (editing in every app), Leader+Tab,
Leader+1 to 9, Leader+Shift+W. Keys that another action had move to the new one, and that one is left with none.

Search, clipboard history, lock, close window, minimise, the halves, maximise, restore, show desktop, Terminal,
quit, new window and the three screenshots can be changed. The Ctrl+Alt forms, PrtSc, F10, log out, the window
switcher, the dock's digits and moving or resizing by dragging cannot. Only the system's menus show the new keys;
what an app writes in its own menus stays.

The setting `keyboard.shortcuts` holds only what was changed, as `name=mods:code` separated by `;` (mods: Shift 1,
Ctrl 2, Alt 4 beside Leader; code: the evdev code; `0:0`: no shortcut). The display server reads it with
`hotkey_config()` (`gui/hotkeys.c`). The page has the same table of actions in
`rust/c3apps/src/apps/prefs/shortcut_rules.rs`; `tools/test_shortcut_rules.rs` fails when the two differ.

While the page waits for keys, its window is in `WIN_TEXT_SHORTCUT`: no shortcut of the system acts but lock and
log out, Leader alone does not open the Start menu, and a key is told to the window as `WK_CODE` + its evdev code
with the modifiers held. Only a system program can ask for this.

```mermaid
flowchart LR
    P["Keyboard page: capture_shortcut()"] -->|"WIN_TEXT_SHORTCUT"| D["display server"]
    D -->|"WK_CODE + code, mods"| P
    P -->|"keyboard.shortcuts"| S["settings"]
    S --> H["hotkey_config()"]
```

**In apps.** Leader works as Cmd does: copy, cut, paste, select all, undo, save, find and every other Ctrl
shortcut of an app. The display server does this in one place (`keymap_event_mods()`): for a printable key
with Leader held the window is told `WIN_MOD_LEADER | WIN_MOD_CTRL`, so no app or widget has to know the key.
Arrows and other special keys carry `WIN_MOD_LEADER` alone, and no key held with Leader types text. Terminal
looks for `MOD_LEADER` first: there Ctrl+C stays the interrupt and Leader+C copies ([terminal.md](../apps/terminal.md)).

```mermaid
flowchart TD
    K["key or button, handle()"] --> S{"the Leader key itself?"}
    S -->|"let go with nothing in between"| T["leader_tapped(): Start menu"]
    S -->|no| H{"hotkey_match()"}
    H -->|a system shortcut| W["lock, log out, window_shortcut()"]
    H -->|none| B{"button with Leader held, over a window?"}
    B -->|yes| D["leader_press(): move or resize"]
    B -->|no| A["keymap_event_mods(), then the focused window"]
```

**Key repeat** happens in one place, the display server: by default after 400 ms a held key repeats 30 times
a second (`keyboard.repeat_delay_ms`, `keyboard.repeat_rate`; `keyboard.repeat` off: never); the keyboard's own repeat events are
ignored. Repeat stops when the key is released, when another window gets the focus, and it pauses while
the app still has unprocessed events, so a slow app never keeps typing after the key is up.

**Waiting for events.** An app reads its events with `win_wait(id, &ev, timeout_ms)` (`sdk/include/win.h`). It
returns 1 with an event, 0 when the time passed with none, and -1 when the window is gone. The timeout is
in milliseconds, with two special values: `0` is a poll that returns at once and never blocks (c3ui uses
it to take everything already queued, so a burst of typing costs one frame), and `WIN_WAIT_FOREVER` sleeps
until an event arrives. A window queues up to 256 events ("Queues" below says what happens when an app falls behind). An app that
waits with a timeout or forever uses no CPU while nothing happens.

### Queues: what may be lost and what may not

An event passes three fixed-size queues on its way to a widget. None of them allocates, none blocks the
side that fills it, and in all of them **only pointer moves are ever merged or given up; a key or button
event, press or release, keeps its place and its order**.

| Queue | Size | When the reader is slow |
|---|---|---|
| The device's buffers (`drivers/vinput.c`) | 64 events per virtio device | They are emptied in the device's interrupt, not by the display server, so they do not fill while the display server draws. A device without an interrupt is emptied each time the display server polls. |
| The driver ring (`drivers/inputring.c`) | 256 events for all devices | Pointer positions are kept as "the latest position", not as events: they are written into the ring only in front of the next button or wheel event, or handed out when the ring is empty, so moves take no room and a click still lands where the pointer was. The last 32 slots take releases only. |
| A window's queue (`gui/evqueue.c`) | 256 events per window | A pointer move replaces the newest waiting move instead of being added, and scroll steps add up. The last 64 slots are for other events only; if the queue still fills, the oldest waiting move gives up its place before any key or button is lost. |

**Every event carries its time** (`win_event.time_us`, microseconds of the monotonic clock, the one of `micros()`
and `CLOCK_MONOTONIC`): `drivers/input.c` stamps what a device delivers as it arrives, the ring keeps the time of
the newest part of a pending pointer motion, and the display server gives the events that input causes that
time (`push_event()` in `gui/compositor.c`); events it sends of its own (focus, resize, frame) get the time they
are sent. A merged move takes the newest move's time. A game can so tell how old an input is when it uses it.

Then `ui::run` takes from the window's queue everything that belongs to one frame (`sdk/rust/meokit/src/intake.rs`):
the characters of a typing burst together, all waiting pointer moves at once (also those lying between
keys), and nothing else; a key, a button or a scroll step always starts its own frame, in order.

- **Merging rule.** Two events merge only if everything but their coordinates is equal: type, button, the
  whole `mods` byte, `down`, `key`, `ch`. The high bits of `mods` are reserved for flags about an event
  (such as its origin); events that differ in a flag are never merged, and the merged event keeps its `mods`
  byte. For the same reason code that asks "is no modifier held" masks with `MOD_MASK` (0x0F,
  `Key::plain()`) instead of comparing the byte with 0.
- **Total exhaustion.** A key or button event is lost only when 256 of them are waiting unread in one queue
  (in the ring: a press when 224 are waiting, a release when 256 are). That is counted and logged once
  (`[input] ...` or `[gui] window ...`).
- **Counters.** The shell command `inputstat` prints, since boot: events taken per device, the largest
  backlog found, how often a device had every buffer in use (`starved`: it may then have thrown events away
  before the system saw them), the ring's depth, merged moves, dropped presses and lost releases, and for
  the window queues the depth, merged, dropped and evicted moves and lost events.
- **No leftovers.** An event is wiped from each place as soon as it has moved on, so typed characters do
  not stay in memory until the place is reused: the device's buffer and the driver's stack copy once the
  event is in the ring (`drain` in `vinput.c`), the ring slot when it is read (`inring_get`), the display
  server's working copy after each turn, the window queue slot when it is read (`evq_pop`), and in c3ui
  the variables that hold the event of a frame and the event kept for the next frame. `evq_wipe()` empties
  and zeroes a whole window queue, for a window that closes. Not wiped: the batch of events that the system
  call layer copies to an app process (`proc/sys_c3.c`), and for ordinary text fields the frame's character
  buffers (they are for password fields and secret editors).
- **Other input drivers** hand their events to the same ring with `vinput_put()`; they need no queue of
  their own.
- **What this cannot fix.** If the whole machine stops running the system for a while (a virtual machine
  that gets no CPU), the device itself throws events away once its 64 buffers are full; `starved` counts
  those moments.

## 2. What a text field does

The behaviour is the same in `text_input`, `password_input` and `text_area` because all three call
`textmodel::handle_key`.

| Keys | Action |
|---|---|
| Left, Right | one character (a whole UTF-8 character, never part of one) |
| Ctrl+Left, Ctrl+Right | one word |
| Home, End | start / end of the line |
| Ctrl+Home, Ctrl+End | start / end of the text |
| Up, Down, Page Up, Page Down | lines and pages (`text_area`) |
| Shift + any of the above | extend the selection |
| Ctrl+A | select all |
| Backspace, Delete | delete a character, or the selection |
| Ctrl+Backspace, Ctrl+Delete | delete a word |
| Ctrl+C, Ctrl+X, Ctrl+V | copy, cut, paste (also Ctrl+Insert, Shift+Delete, Shift+Insert) |
| Ctrl+Z | undo |
| Ctrl+Y, Ctrl+Shift+Z | redo |
| Enter | `text_input`: submit. `text_area`: new line with the indentation of the current one |
| Tab | `text_area`: four spaces |

Mouse: click places the caret, dragging selects, Shift+click extends the selection, double-click selects a
word. Typing, pasting, Backspace and Delete replace the selection.

Undo keeps up to 200 steps per field. A run of typing is one step per word (with the spaces after it), a
run of Backspace is one step, and moving the caret starts a new step. If the app replaces the text of a
field itself, that field's history starts again.

Every other key is left alone (`Outcome::Ignored`): Ctrl+S, Escape, function keys and so on stay available
to the app and to its menu shortcuts.

**Password fields** (`ui.password_input`) show one dot per character, refuse copy and cut, treat the whole
content as one word (so word movement and double-click reveal nothing) and bypass input methods. Pasting
into them works.

A password field also leaves no copy of what was typed (`textmodel.rs`, "passwords"):

- **No undo history.** Nothing is recorded, so Ctrl+Z and Ctrl+Y do nothing; a field that becomes a
  password field has what it recorded erased.
- **One buffer, never reallocated.** The app's `String` gets room for `PASSWORD_MAX` = 256 bytes on first
  use (if it has to move for that, the old buffer is zeroed) and input that would not fit is refused, typed
  or pasted. Edits are made in place.
- **Zeroing.** After every edit the unused part of the buffer is zeroed, so deleted characters are gone. The
  strings a paste passes through and the per-frame character buffers of c3ui are zeroed after use.
  `ui.password_wipe(&mut text)` (model: `wipe_password`) zeroes the whole buffer and empties the field;
  `SecretText` does it when dropped. A plain `String` that the app drops without wiping is not erased: the
  toolkit cannot see that.
- On the way to the field a typed character passes the input driver's ring and the window's event queue;
  each slot is cleared when it is read ("Queues" above).

### Which fields are safe for secrets

| Field | Safe for secrets | Why |
|---|---|---|
| `ui.password_input(&mut String)` | yes, up to 256 bytes, one line | masked, no undo, fixed buffer, zeroing, never copied out |
| `ui.text_area` over `Editor::secret(max_bytes)` | yes, up to the limit the app gives, several lines | no undo, fixed buffer, zeroing, copies only as a clipboard secret; masked on request (`set_masked`) |
| `ui.text_input(&mut String)` | **no** | undo history keeps what was typed and deleted; the string is reallocated as it grows and old buffers are not zeroed; Ctrl+C puts it on the ordinary clipboard |
| `ui.text_area` over `Editor::new()` / `with_text` | **no** | the same, with up to 200 undo steps (512 KB) |

**The secret editor** (`Editor::secret(max_bytes)`, for keys, tokens and secure notes; a password manager
uses 16 KB per field):

**Masking** (`Editor::set_masked(true)`, off by default, secret editors only) draws one `*` per character; line
breaks stay. The drawing code, the measuring of widths and a TEST build's `uidump` are given asterisks made from
character counts, never the text. While masked there is no copy and no cut (menu, keys and `copy()`/`cut()`),
Ctrl with the arrows or Backspace goes to the ends of the line, not of words, and a double click selects the
line. Showing it again changes only that. The number of characters and lines is visible: that is what a mask
shows.

- No undo history; Ctrl+Z and Ctrl+Y do nothing.
- The buffer is reserved once, at `max_bytes`, when the editor is made, and never reallocated. Typing or
  pasting that would not fit is refused whole (`take_paste_refused()` says so once, after a paste). Edits are
  made in place and bytes the text no longer covers are zeroed.
- `set_text(..)` wipes the old text and copies the new one into the same buffer (a text longer than the
  limit is refused and leaves the editor empty); `wipe()` empties it; dropping the editor wipes it.
- Copy and cut (keys and `Editor::copy/cut`) are refused until the app calls `set_copy_ttl(ms)`. Then the
  selection goes to the clipboard as a secret with that time to live (`sys::clipboard_set_secret`, see
  "Secrets" below; the clipboard takes up to 1 MB), never as ordinary clipboard text. Pasting into the
  editor works; the strings a paste passes through are zeroed.
- The app must not assign to `editor.text` or grow it itself (that would reallocate and leave a copy); it
  may read it.
- The characters typed in one frame are zeroed in c3ui's per-frame buffers once the editor has taken them,
  as for `password_input`.
- Not covered: whatever the app does with the text it reads.

## 3. Clipboard

The clipboard is a system service, `kernel/clipboard.c` (`include/clipboard.h`): one item, stored in kernel
memory, so it outlives the app that copied it and can be handed to an app that shares no memory with the
first. It is on the system side, not in the toolkit, because apps are becoming separate processes with
private memory, and because access has to be decided by something the apps cannot bypass.

- Data: UTF-8 text, at most `CLIP_MAX` = 1 MB. The limit is a cap, not a reservation: the clipboard holds
  one heap block of exactly the size of the item, and nothing when it is empty. Text that is not valid
  UTF-8 or is too large is refused whole (never cut short), and the previous item is kept. A reader with a small buffer gets whole
  characters only.
- The item has a type (`enum clip_type`); only `CLIP_TEXT` exists. Another kind of data is a new enum value
  plus its validation in `clip_put`.
- Access: apps go through `win_clip_set`, `win_clip_get`, `win_clip_size` in the display server, which
  allow only **the app that owns the focused window**. A background app can neither read what the user
  copied nor replace it. A sandboxed app also needs the `clipboard` permission to read, except right after the
  user pasted into its window (Ctrl+V, Shift+Insert, the history, the menu bar's "Paste"): the display server sees that gesture
  itself and allows one read ([sandbox-design.md, "Paste"](../security/sandbox-design.md#paste-by-the-users-own-action)).
  `win_clip_has` tells the focused app only whether there is text.

### Secrets (copied passwords)

A password manager must be able to put a password on the clipboard and be sure it does not stay there. Only
the focused app may use the clipboard, so the app cannot do that by itself once another window is in front.
The system does it:

- `win_clip_set_secret(text, bytes, ttl_ms)` (Rust: `sys::clipboard_set_secret(text, ttl_ms)`) stores the
  item like `win_clip_set`, focus required, with a **time to live**. When the time is up the kernel removes
  the item, whatever window has the focus and whether or not the app still runs. `ttl_ms` = 0 means no
  expiry; the most that is accepted is `CLIP_TTL_MAX_MS`, 10 minutes, and a longer time is refused.
- How expiry works: every read (`clip_size`, `clip_read`) first checks the deadline, so an expired item is
  never handed out even if nothing else runs; and the display server calls `clip_expire()` once a second,
  so the bytes are also wiped from memory within a second of the deadline when nobody reads. There is no
  kernel timer object and nothing to allocate.
- `win_clip_clear_own()` (Rust: `sys::clipboard_clear_own() -> bool`) lets the app take its secret back
  early, **without the focus** (on lock, auto-lock, exit). It removes the item only if it is still the
  secret that this app instance put: the item remembers its owner (task id and task serial), and any later
  copy, by any app including the same one, replaces the item and with it the owner. So it can never remove
  what the user copied since.
- The item carries the flag `CLIP_SECRET` (`clip_flags()`). **Rule for anything that shows or keeps clipboard
  content** (a history, a viewer, sync): skip items with this flag. The clipboard history below does.
- `clip_wipe_secret()` removes the item if it is a secret, whoever put it. It is meant for screen lock and
  log out: `gui/session.c` calls it when the screen locks and, before the whole clipboard is cleared, at
  log out (docs/ui/login-lock.md).
- **Zeroing.** Every buffer that held clipboard data, secret or not, is overwritten with zeros before it is
  freed: on replace, clear, expiry and wipe. The clipboard keeps exactly one copy of the data.

Not covered: an app that pasted the secret keeps its own copy, and reading is still tied to focus and the
sandbox permission, not to a paste gesture.

In Rust: `sys::clipboard_set(text) -> bool`, `sys::clipboard_text() -> Option<String>` (and
`sys::clipboard_get()`, which returns an empty string for "nothing"). Apps rarely need them: the text
widgets handle the shortcuts, and `Editor::copy/cut/paste` serve an Edit menu.

### Clipboard history

The display server keeps a short list of earlier copies (`gui/cliphistory.c`, `include/cliphistory.h`) and shows
it in a popup (`gui/clippopup.c`). There is no system call: no app can read or change the list, and an app only
ever receives the one entry the user pastes, through the clipboard.

- **What is kept:** text that an app put on the clipboard with `win_clip_set`. A **secret**
  (`win_clip_set_secret`, which password fields and password managers use) is never recorded, and neither is
  text of nothing but white space or larger than 256 KB (it is still on the clipboard).
- **Limits:** 25 entries, at most 10 of them pinned, 1 MB of text together. The oldest entry that is not pinned
  goes first. Copying a text again moves it to the top and keeps its pin.
- **Lifetime:** memory only, never written to disk. It stays when the screen locks; the end of the session
  (log out, shut down, restart) clears it together with the clipboard. Buffers are zeroed before they are freed.

**The popup** opens with Leader+Shift+V or Ctrl+Alt+V, centred across the screen with its top a fifth of the way down. Pinned entries come first, and the first entry
is selected. Each row shows the first line of its text and, for a longer text, the number of lines.

| Input | What it does |
|---|---|
| Up, Down, mouse wheel | move the selection, scroll (12 rows fit) |
| Enter, click on a row | paste into the window that had the keyboard, and close |
| P, the pin icon | pin or unpin |
| Delete, Backspace, the cross icon | remove the entry |
| "Clear all" | remove every entry, pinned ones too, and empty the clipboard |
| Escape, click outside | close |

**Pasting.** The chosen entry becomes the clipboard item and the window gets a `WIN_EV_KEY` with `WK_PASTE`, a
code no keyboard produces. Text fields and editors (`textmodel.rs`) and the Terminal handle it like their paste
keys; an app that ignores it still finds the text on the clipboard. The app reads it under the same focus and
permission rules as any paste.

**What may not happen.** The popup takes input from the real keyboard and pointer only: injected input
(`win_inject`) can neither open it nor do anything while it is open. The login and lock screens, the
administrator dialog, a permission prompt and the shutdown panel close it and keep it from opening. A program
with the screen capture permission does see an open popup in its picture, as it sees every window.

```mermaid
sequenceDiagram
    participant A as app
    participant G as gui task (compositor.c)
    participant H as cliphistory.c
    participant P as clippopup.c

    A->>G: win_clip_set(text)
    G->>H: cliph_add (not for a secret)
    Note over G: Leader+Shift+V, from a real keyboard
    G->>P: clippop_open
    G->>P: keys, pointer, wheel
    P->>H: list, pin, remove
    P-->>G: CLIPPOP_PASTE, the entry is on the clipboard
    G->>A: WIN_EV_KEY, WK_PASTE
    A->>G: win_clip_get
```

## 4. Input methods (for other languages, later)

Between the keymap and the window there is one stage, `gui/inputmethod.c` (`include/inputmethod.h`). While
the focused window has a normal text field focused, every key press is offered to the active input method:

```c
struct input_method {
    const char *id, *label, *name;                              /* "en", "EN", "English (US)" */
    void (*reset)(void);                                        /* caret moved, focus changed */
    bool (*key)(const struct im_key *in, struct im_result *out);/* true = consumed */
};
```

A method that consumes a key answers with an edit: *delete N characters before the caret, then insert this
text*. The display server turns that into ordinary Backspace and character events, so composing methods
work in every app with no support in the app. A window says what has its keyboard focus with
`win_text_input(id, WIN_TEXT_NONE | WIN_TEXT_NORMAL | WIN_TEXT_PASSWORD)` (a fourth mode, `WIN_TEXT_SHORTCUT`, is
for [shortcuts](#other-keys-for-a-shortcut)); the c3ui text widgets do it
automatically, and the default is `WIN_TEXT_NONE`. Input methods never see keys meant for a password
field, a terminal, a list or a game.

- Add a method: `im_register(&my_method)` at start-up.
- Select: the setting `input.method` holds the id (default `en`); `im_select("en")` writes it, and any app
  may set it through the settings API. It is saved with the other settings.
- Read, e.g. for a status block in the top bar: `im_current()->label` gives `"EN"`; redraw when
  `settings_version()` changes.

Only the pass-through English method exists. Not built: pre-edit text (an underlined, uncommitted
composition drawn by the field); the replace-before-caret model above covers Latin-script methods, while
candidate-window methods (Chinese, Japanese) will need it. There is no shortcut to switch methods yet,
because there is only one.

## 5. Tests

`tools/test-input.sh` runs on the host (needs `cc` and `rustc`):

- `tools/test_keymap.c`: every key of the layout with Shift, Caps Lock, Ctrl, Alt, the numpad with and
  without Num Lock, special keys, modifiers, the Leader key and its swap with Alt.
- `tools/test_evqueue.c` and `tools/test_inputring.c`: the two queue policies above: a flood of moves with keys
  and clicks in it (every key and button arrives in order, each click at the position the pointer had, the
  last position correct), moves with different `mods` not merged, the reserved room, eviction of a move
  before a key, total exhaustion counted, slots cleared after reading, index wrap-around.
- `tools/test_hotkeys.c`: the global shortcut table: each shortcut in both forms, combinations that must stay with
  apps, lock keys, the login and lock screen, the user's own keys and how a menu writes them.
- `tools/test_shortcut_rules.rs`: the Keyboard page's side: the setting's text, which keys are refused, and that
  its table of actions equals the display server's.
- `tests/cases/56_keyboard_settings.py` (QEMU): a shortcut given other keys on the page, Caps Lock as Ctrl, repeat off.
- `rust/c3apps/src/intake.rs`: a burst of characters, Backspace, pointer moves, Enter, releases and a click
  reaches the widgets once and in order; typing with a moving pointer still costs one frame.
- `tools/test_appmenu.c` and `sdk/rust/meokit/src/menumodel.rs` (`#[cfg(test)]`): the menus of an app, both ends:
  the description the toolkit writes, its parsing by the display server with every limit, and which key press a
  shortcut text stands for.
- `tools/test_clipboard.c`: set/get, size limit, UTF-8 validation, short buffers, clear; secrets: expiry with
  a test clock (also across a wrap of the clock), the owner's clear against a stranger's and after something
  else was copied, the wipe at lock, and that every buffer is zero when it is freed.
- `tools/test_cliphistory.c`: the clipboard history: order, repeats, pins, the entry and byte limits, secrets and blank
  text not recorded, buffers zeroed before they are freed, one-line previews that never split a character.
- `sdk/rust/meokit/src/textmodel.rs` (`#[cfg(test)]`): typing, UTF-8 boundaries, movement, selection, words,
  undo/redo, clipboard keys, paste filtering, Enter and Tab, password mode, keys left to the app; password fields: no undo
  history, a buffer that never moves or grows up to the 256-byte limit, bytes zeroed after deletion and by
  the explicit wipe, nothing reaching the clipboard; the secret editor: no history, the buffer unchanged up
  to its own limit and after a paste, input beyond the limit refused whole, the buffer zeroed by a new
  text, copy and cut only through the clipboard's secret path with the time to live. Wiping when an editor
  is dropped is not covered by a host test (the `Editor` type needs the drawing library).
- `tools/test_size.rs`: how sizes are written (`sdk/rust/meokit/src/size.rs`): units, the decimal below 100 and
  none from 100 up, the steps between units.
- `sdk/rust/meokit/src/focus.rs` (`#[cfg(test)]`): Tab and Shift+Tab order and wrap-around, widgets that appear
  and disappear, a text area keeping plain Tab, Enter/Space only for the focused widget, lists and rename
  fields keeping their keys, a grabbed keyboard, a dialog trapping Tab and giving the focus back, a
  destructive dialog starting on Cancel, Escape cancelling an open dialog.

If the C tests fail to link with `ld: library 'System' not found`, the default macOS SDK on that machine is
broken; run `SDKROOT=$(xcrun --sdk macosx --show-sdk-path) tools/test-input.sh`.

QEMU checks: Tab and Shift+Tab through System Settings with the focus ring, Space
on the focused switch, the reset dialog taking the focus, keeping Tab inside and giving the focus back,
the Files list and its rename field keeping Enter and the arrows, 240 keys typed at 180 keys per second
into Editor with none lost (the saved file compared with what was sent), and a 401,408-byte document
copied in one Editor window and pasted into a second one (same SHA-256 on both files). Screenshots 26 to
28: "Reset all settings?" opens with the focus on Cancel, Enter (and Escape) close it with nothing reset,
Tab then Enter resets. When testing fast
typing through QMP, send each key as its own `input-send-event`: QEMU's virtio keyboard has 32 buffers and
throws away a whole batch that does not fit, before the guest sees any of it.

`hellogui secrets` opens a test window for the secret paths: buttons that put a secret with a 30 s time to
live, make an ordinary copy, call `clipboard_clear_own` at once or 8 s later (so it can run while another
window has the focus; the result is also printed on the console), a password field with its byte count and
a Wipe button, and a 64-byte secret editor. Checked with it in QEMU (screenshots 29 to 32): the secret
pastes into Editor 13 s after the copy and no longer at 41 s; the unfocused app's `clipboard_clear_own`
returns true and the paste is then empty; after an ordinary copy it returns false and that text still
pastes; the password field stops at 256 bytes with its capacity unchanged, refuses a paste that does not
fit, ignores Ctrl+Z, Ctrl+C and Ctrl+X, and Wipe empties it; the secret editor refuses a 250-byte paste and
stops typing at 64 bytes; its selection copies to another app; undo and redo still work in Editor.

## 6. Typing latency

How long it takes from a key press to the new character on the screen, and where the time goes.

**Method.** Build with the probe: `make BUILD=build-lat SOC_CFLAGS=-DINPUT_LATENCY`. The display server
then follows one key at a time and prints a `[lat]` line per key on the console, in microseconds:
`queue` (key read by the display server until the app takes the event), `first` and `app` (until the app
has finished its first and its last frame for that key), `wait` (until the display server starts the
composite that shows the last frame), `compose` (that composite, including the copy to the screen),
`ncomp` (composites done for the key) and `total`. The probe compiles to nothing in a normal build. Keys
were sent through QMP one at a time, each after the previous `[lat]` line, into Editor at the default
800x600 resolution: 50 keys into an empty document, then 50 at the top and 30 at the end of a document of
401 KB (4097 lines).

QEMU emulates the CPU in software, so wall-clock numbers depend on how busy the host is. To get numbers
that do not, the measurement was also run with `-icount shift=0`: the guest clock then advances one
nanosecond per executed instruction, i.e. the times are those of a CPU that runs 1000 million instructions
per second, whatever the host does. Those numbers repeat to within a millisecond and are the ones to
compare after a change; they are not a prediction for a particular real machine.

**Results, instruction-count time** (`-icount shift=0`; median / worst, ms):

| Stage | Short line | 401 KB document |
|---|---|---|
| Input handling (`queue`) | 0.0 / 47.6 | 0.0 / 47.5 |
| App, first frame (`first`) | 18.5 / 66.0 | 32.4 / 79.9 |
| App, both frames (`app`; includes one composite that runs in between) | 84.5 / 131.9 | 107.4 / 155.0 |
| Wait for the display server (`wait`) | 7.5 / 8.7 | 7.6 / 8.7 |
| Final composite and copy to the screen (`compose`) | 47.6 / 47.6 | 47.5 / 47.5 |
| **Key to final frame on screen (`total`)** | **139.6 / 188.0** | **162.6 / 257.5** |

Typing at the end of the large document gives the same numbers as at its top (163.1 / 209.6).

**Results, wall clock** on a 10-core Mac with 18 to 27 other QEMU processes running (load average 15 to
38), so heavily inflated; median / worst, ms: short line 264.8 / 866.7, large document 789.2 / 1881.9. A
quiet-host wall-clock run is still to be done.

**Where the time goes.** For each key the app draws its whole window twice (c3ui runs a second pass after
every input event so that state changed by the event is shown), and the display server composites the
whole screen twice, once after each of those frames. With the short line that is 2 x 18.5 ms of app
drawing and 2 x 47.5 ms of compositing out of 139.6 ms: the full-screen composite is the largest single
cost (about two thirds), the whole-window redraw of the app is about a quarter, and input handling
(keymap, input method, queueing) is not measurable. The worst cases are one more composite (47.5 ms) that
happens to fall on the same key, for the clock or the blinking caret. A large document adds about 14 ms to
each app frame. So redrawing everything for every key is the cost, at both levels: the first frame alone
would be on screen after roughly 75 ms instead of 140 ms, and damage-limited drawing and compositing would
cut each part further. That work belongs to the rendering path and is not done here.

**Idle.** With the same host load, QEMU used 5.8 % of one host core for an empty desktop and 23.9 % with
System Settings, Editor and Files open and untouched (60 s each), identical before and after `win_wait`
with timeout 0 became a pure poll. Nothing spins; the cost with windows open is each app redrawing its
window every 500 ms for the caret, and the composite that follows.

## 7. Limits

- US layout only; no dead keys or AltGr.
- Key repeat and shortcuts are one setting for the whole system, not per user or per app.
- Menus in the menu bar cannot be opened from the keyboard yet (their Ctrl shortcuts work).
- `text_area` redraws the whole window for each key; with very fast typing several keys share one frame.
