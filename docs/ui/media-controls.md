# Media controls

What plays is shown in the popup of the bar's speaker ([audio-design.md](../system/audio-design.md#the-sound-control)) and on the
lock screen (design board `MusicLock`), and can be paused and skipped from there and with the media keys, also when the player's window is closed. Music publishes an
entry today; Video can. **Planned:** installed apps, the player's position.

## The idea

The display server keeps a small table of **what plays**. An app that plays publishes one entry and takes the
commands that are sent to it. The sound popup, the lock screen and the media keys read the table and send commands.
The table lives in the display server because all three readers are there, as the notification history is.

No new channel between apps is made: an app talks to the display server with system calls, as for notifications and
windows.

## Interface (`sdk/include/media.h`)

`struct media_info` (its own size first, state, buttons, a title and an artist of 96 bytes, a 32 x 32 cover) with
`media_publish()`, and `media_wait(&button, timeout_ms)` for the commands. One entry for each process. An app
publishes when the song, the state or the picture changes. The entry is named by the first task of the process, as
windows are, so any thread of the program may publish or wait.

**Older kernels.** A player that is updated on its own ([app-kernel-split.md](../system/app-kernel-split.md)) may run on a
kernel without these calls. They answer `ENOSYS`; `meokit::media::Entry` notes it, asks no more
(`is_supported()`), and the player works without controls. Nothing needs them, so `C3_ABI_VERSION` was not raised:
a newer Music stays installable on such a kernel.

**Commands.** `media_wait` gives one of the three buttons. An app without a window waits in it instead of sleeping.
An app with a window also gets `WIN_EV_MEDIA` on its windows, which only wakes its event loop; it then calls
`media_wait` with 0. A paused player with an open window therefore still uses no processor time. At most 8 commands
wait; more are dropped, and the display server never waits for an app.

**Rust.** `meokit::media::Entry`: `publish`, `remove`, `wait`.

**Lock order.** The display server's lock, then the lock of `gui/media.c`. That file takes no other lock while it
holds its own: the app's windows are woken after it is given up.

## Rules

| Question | Rule |
|---|---|
| Two apps play | The one that last went to `MEDIA_PLAYING` is shown and gets the media keys. Pausing it does not change that. When its entry goes, the one that started before it takes its place |
| The app ends or is killed | The entry goes with the process (the same clean-up that closes its windows). Nothing has to be remembered by the app |
| More than 4 entries | The oldest paused one is dropped |
| Log out | All entries are removed once nobody is signed in. A player with a window that is asked to close for a log out, shut down or restart ends at once; one without a window is ended with the session's processes |
| Another user | An entry belongs to the user of its process. Only the signed-in user's entries are shown or commanded |
| Paused and the window closed | The app keeps its entry for 10 minutes, then saves its state and ends |
| Locked screen | The entry is shown under the lock box with title, artist, cover and buttons. A button of the card acts when released over it, as the other buttons of that screen do; those of the sound popup act on the press, as the rest of that popup does. The buttons and the media keys send the three commands and nothing else. They take no keyboard focus. Only the real devices count: injected input is dropped while the screen is locked. Not on the login or first-start screen |
| What an app sends | The kernel copies a structure of fixed size, ends both texts with 0, cuts them at a character boundary and replaces control characters with spaces. `state` and `buttons` outside the list are refused. The cover is pixels only: no picture format is decoded in the display server |
| How often | At most 20 publishes in a second for one process; more return `EBUSY`. A removal is always taken |

## Media keys

`KEY_NEXTSONG` (163), `KEY_PLAYPAUSE` (164) and `KEY_PREVIOUSSONG` (165) are taken by the display server before any
window (`gui/compositor.c`) and sent to the shown entry; with no entry they do nothing. QEMU's `virtio-keyboard`
passes them (QMP `input-send-event` with `audionext`, `audioplay`, `audioprev`: **checked**). The volume keys (113 to
115) arrive too and do nothing yet: **Planned**.

## Permission

Only system apps may publish, told by `struct proc.is_system` (where the program was loaded from), never by a name.
An entry is text that appears on the locked screen under no app name, so an installed app could imitate the system
with it. Opening this to installed apps needs a permission of its own and the app's name in the entry.

## Code

| File | What |
|---|---|
| `gui/media_core.c` | the table and its rules, without the kernel; host tests in `tests/host/test_media.c` (`tools/media-test.sh`) |
| `gui/media.c`, `media_gui.h` | the lock, the waiting, the row of the sound popup and the card of the lock screen |
| `proc/sys_media.c`, `sdk/user/lib/media.c` | the system calls 0x10E0 and 0x10E1 |
| `gui/compositor.c`, `gui/session.c` | a few calls into `gui/media.c` |
| `sdk/rust/meokit/src/media.rs`, `rust/music/src/now_playing.rs` | the binding and Music's side |
| `rust/c3apps/src/bin/mediaprobe.rs` | a second player for tests, in the image with `TESTS=1`: `mediaprobe <title> [seconds]` prints the commands it gets |

The design board `MusicQuick` draws the row in Quick controls; it moved to the sound popup, which only a build with
`AUDIO=1` has.

## Checked in QEMU

Four cores, 800 x 600, a user with a password: the row (then in Quick controls) and its three buttons; the media keys with
the window open and closed; on the locked screen the three buttons and the keys, unlocking with the card there, and
an injected media key refused (`gtest inj key 164 1`, image built with `TEST=1`); a second player of the same user
takes the panel, one of root is not shown; a killed player's entry goes; a paused player without a window is still
there after 9 minutes 30 seconds and gone after 10 minutes 30, with its session saved; log out ends the player and
the next sign-in shows nothing; without a sound device the row and pause work; Music installed as an update of its
own (`SYSAPP_TEST=1`) publishes. Screenshots at 800 x 600 and 1280 x 800, both themes. **Not checked:** a newer
Music on a kernel without these calls, real hardware.
