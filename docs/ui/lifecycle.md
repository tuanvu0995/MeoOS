# App lifecycle: closing, logging out, shutting down

How an app learns that its window is about to go, and how unsaved work is kept when the user logs out, shuts
down or restarts. Code: `gui/ending.c` (the waiting and the panel), `gui/compositor.c` (delivery, hold texts),
`kernel/power.c` (forced paths), `sdk/rust/meokit/src/ui.rs` (the toolkit). Interface: `sdk/include/win.h`.

This covers apps **with a window**. Background services and programs without a window get no notice yet
(**Planned**).

## The close request

An app is asked to close with one event, `WIN_EV_CLOSE`. Its `key` says why:

| `key` | `ui::CloseReason` | Sent when |
|---|---|---|
| `WIN_CLOSE_WINDOW` (0) | `Close` | the close button of that window |
| `WIN_CLOSE_SIGN_OUT` (1) | `SignOut` | the user logs out |
| `WIN_CLOSE_SHUTDOWN` (2) | `Shutdown` | the machine is being switched off |
| `WIN_CLOSE_RESTART` (3) | `Restart` | the machine is restarting |

Only the display server creates the event, so an app can neither send it to another window nor choose the
reason. The answer is `win_close`. An app that does nothing keeps its window.

## Writing an app

With `ui::run`, a window closes by itself on any of these unless the app takes over:

```rust
ui::run("Notes", 400, 300, |ui| {
    ui.intercept_close(true);
    if ui.close_requested() {
        if unsaved {
            if ui.close_reason() != ui::CloseReason::Close {
                ui.hold_close("The note has unsaved changes");
            }
            ask = true;          // show a dialog: Save, Discard, Cancel
        } else {
            ui.close();
        }
    }
});
```

* `close_requested()` is true for one call of the closure; `close_reason()` is meaningful in that call.
* `hold_close(text)` tells the user why the window is still there. The system shows the text beside the app's
  name (a name the system gives, not the window title). Control and direction characters are removed and at
  most 95 bytes are kept. It does not by itself hold anything back. The user's "Cancel" clears it.
* Ask only when there is something to lose. A window that stays open for no reason delays every shutdown.
* Saving at once, as the user works, is better than asking: a power cut sends no event.

In C: `ev.key` of `WIN_EV_CLOSE`, and `win_hold_close(id, text)`.

## From the screen: ask, then wait for the user

"Log out", "Restart" and "Shut down" in the menus, Ctrl+Alt+Backspace, and the "Restart" and "Shut down"
buttons of System Settings (`system_shutdown_request()`; from Rust `settings::power_request`), and the
"Restart" of Software Update (`update_restart()`):

1. Every window gets `WIN_EV_CLOSE` with the reason. The desktop stays usable.
2. When no window is left the action happens. With no window open it happens at once.
3. If windows are left after 1.5 s, a panel at the bottom of the screen, a small window titled with the
   action, counts the apps that are still open and lists them: the icon and the name the system knows the app
   by (a loose program file is "app:" and its file name), under it the app's hold text; four by name, the rest counted. Its buttons are **Cancel** (also the red
   button of the title bar) and **Shut down anyway** (**Restart anyway**, **Log out anyway**). The apps stay
   usable, so their "Save changes to ...?" dialogs can be answered; the action happens as soon as the last
   window is gone. A click on a listed app brings it to the front. A press in the first half second after the
   panel appears does nothing. An app started while the panel waits is asked too.
4. Nothing happens on its own: the panel stays until the user chooses or the apps close.

While a file chooser is open (Editor saving a new file), the panel steps aside: the chooser is large and
the panel would cover its buttons. It comes back when the chooser closes. The chooser is part of the app that
opened it: it is not listed and gets no close request of its own, from the moment its window exists (the window
records that its program was started to stand over that one).

While a request is waiting, a different one takes its place and the apps are asked again with its reason; there
are never two. Locking the screen drops the request, and the user
stays signed in. "Cancel" drops it too; apps that closed meanwhile stay closed, and an app may still show the
question it opened.

The panel is drawn by the display server above every window, so no app can cover it, and injected input cannot
press it ([gui.md](../graphics/gui.md#injected-input-and-trusted-windows)). It is used with the pointer only. The trusted
windows of the system (a permission prompt) are neither asked nor listed.

"... anyway" continues as before: a log out asks the windows once more and ends what is left after 1.5 s
([login-lock.md](login-lock.md)); a shutdown or restart writes what the system holds and goes.

## Forced paths: a bounded wait, no question

| Path | What apps get |
|---|---|
| `reboot`, `poweroff` (console, SSH), `sys_power()` of a program, `update apply -r`, `cron` | `WIN_EV_CLOSE` with the reason; the system goes down when the windows are gone, after 5 s at the latest |
| `session logout`, a removed account | the log out of [login-lock.md](login-lock.md): `WIN_EV_CLOSE` (sign out), 1.5 s, then the apps are ended |
| The Restart and Shut Down buttons of the login screen | nothing: no app of a user runs there |
| A power cut, the watchdog, a crash | nothing |

The app that itself asked for the restart or power-off is not waited for. When there are windows to wait for,
a task named `poweroff` carries the shutdown out, so it finishes even if closing a window ends the program
that asked for it (a Terminal and the shell that typed `reboot`).

## Limits and what is not done

* Background services, programs without a window and background tasks of apps are not told (**Planned**).
* End task in Task Manager ends a program without asking. `kill` sends a signal
  ([syscall-design.md](../kernel/syscall-design.md#signals)): a program that handles `SIGTERM` may save first, any other
  ends at once. The system itself sends no signal: what is left after a log out, a shutdown or a restart is
  ended without one (**Planned**: `SIGTERM` as the notice to programs without a window).
* No events for going to the background, low memory or suspend (**Planned**; there is no suspend).

## Tests

`tests/run.sh lifecycle` (`tests/cases/14_lifecycle.py`): Cancel keeps unsaved text, Save lets the shutdown go
on, "anyway" with a hung app, apps that close by themselves, log out, locking while waiting, and the bounded
wait of a console `poweroff`.
