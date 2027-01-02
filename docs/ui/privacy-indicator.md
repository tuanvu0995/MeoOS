# The privacy indicator: camera, microphone, screen

When an app uses the camera, records from the microphone or captures the screen, a red sign is in the top bar,
on the login and lock screen, and at the top right of a full screen window. The display server draws it from a state the kernel keeps, so an app can
neither draw one nor hide one: no system call writes the state.

| Part | State |
|---|---|
| State and interface (`include/privacy.h`, `kernel/privacy.c`) | built; tested on the build machine (`tests/host/privacy_test.c`) |
| Signs, popup, lock screen (`gui/privsign.c`) | built; `tests/cases/34_privacy_signs.py` |
| Microphone reported by the audio system (`recording()` in `audio/audio.c`, images built with `AUDIO=1`) | built; not tested with a recording app |
| Camera reported by the camera core | built ([camera-design.md](../apps/camera-design.md)) |
| Screen: every successful `C3_win_capture` of an app that is not part of the system (`proc/sys_c3.c`) | built; `tools/capture-qemu-test.py`. A remote screenshot (`win_screenshot`) lights no sign |
| Screen recording by Capture: the red "Stop recording" cell (`win_set_recording`), not one of these signs, since Capture is part of the system | built |

## Parts

```mermaid
classDiagram
    class audio["audio/audio.c"] { recording(recorder, on) }
    class camera["camera core"]
    class privacy["kernel/privacy.c"] {
        +privacy_begin(kind, app_id, uid)
        +privacy_end(kind, app_id, uid)
        +privacy_active(kind, ids, max) int
        +privacy_version() uint32
        -table[16]
        -unnamed[kinds]
        -kind_until[kinds]
    }
    class privsign["gui/privsign.c"] {
        +privsign_update() bool
        +privsign_layout(right, out) int
        +privsign_draw(surface, sign, y)
        +privsign_apps(out) int
        -order[kinds]
    }
    class compositor["gui/compositor.c"] { top bar, popup }
    class session["gui/session.c"] { lock screen bar }
    audio --> privacy : begin / end
    camera ..> privacy : begin / end
    privsign --> privacy : reads
    compositor --> privsign
    session --> privsign
```

## From a recording to the sign

```mermaid
sequenceDiagram
    participant A as audio (holds its lock)
    participant P as privacy.c (kernel lock)
    participant G as display server task
    A->>P: privacy_begin(PRIV_MICROPHONE, "music", uid)
    Note over G: once per turn of its loop
    G->>P: privacy_version()
    P-->>G: a new number
    G->>G: privsign_update(), mark the bar damaged
    A->>P: privacy_end(..)
    Note over P: the kind stays active 2 s more
    G->>P: privacy_version() (after the 2 s)
    P-->>G: a new number
    G->>G: the sign goes
```

The display server is not woken and nothing calls into it: it already runs every few milliseconds and compares
one number. So a driver can report from under its own lock.

## Interface for those who capture

The prototypes and their rules are in [include/privacy.h](../../include/privacy.h). In short:

- Call `privacy_begin()` when data starts to flow and `privacy_end()` when it stops, with the same kind, name
  and uid, on **every** way out: close, the process ended, the permission withdrawn, the device unplugged. An
  end that is missing leaves the sign on until the next boot.
- The name is the app id; a program without one passes its process name.
- Neither call sleeps or calls back. Not for interrupt handlers.

## Rules of the state

- Counted per kind, name and user. The popup lists a name once.
- A kind stays active for 2 s (`PRIV_HOLD_MS`) after its last end, so that a short capture is seen. The signs do
  this, not the drivers.
- The table has 16 entries. When it is full, a new begin takes the place of an app that is only being held; if
  every entry is in use, the begin is counted without a name. The kind is active until that count is back to
  zero, and the popup shows "Other apps". A full table never turns a sign off.

## What the user sees

- **Signs**: red cells (`UI_DS_RED`, the icon in the dark on-colour in both themes), one per kind, left of the
  bell. A new one goes to the far left; the others keep their place until one ends. Nothing else in the bar
  moves. On a crowded bar a sign lies over the last window cells, never the other way round.
- **Popup** (click a sign): one row per app with its icon, its name and the icons of what it uses. It follows
  the state while open and closes when nothing is left. A row opens System Settings > Privacy with that app
  chosen (apps of the system image are not listed there).
- **Over a full screen window** ([gui.md](../graphics/gui.md#full-screen)), which has no top bar: the same 24 px cells alone,
  flush in the top right corner, 2 px apart, in one order from left to right (screen, camera, microphone), only while
  something records, drawn by the display server over the app, also while the pointer is hidden. A click opens the
  popup below them; it does not reach the app and full screen stays.
- **Login and lock screen**: the same signs left of the input language; a click does nothing.
- The meaning of each sign is in `privsign_label()` ("Camera in use", "Microphone in use", "Screen being
  captured"). The display server has no accessibility interface yet, so only the test dump (`wininfo`) reads it.

## Testing

`make -C tests/host` runs `privacy_test`: counting, the hold time with a set clock, the full table, four
threads. In QEMU a `TEST=1` image has the command `privsign begin|end camera|microphone|screen <name> [uid]`
(`gui/test_hooks.c`; a normal image does not have it), used by `tests/cases/34_privacy_signs.py`.
