# Login screen, lock screen and log out

MeoOS boots to a graphical login screen. Signing in starts the desktop; the session can be locked and ended.
All of it is part of the display server (`gui/session.c`, hooked into `gui/compositor.c`), not an app.

| State (`session_state()`) | Screen | Input goes to |
|---|---|---|
| `SESSION_NONE` | login screen | the login screen |
| `SESSION_ACTIVE` | desktop: top bar and windows | windows, as before |
| `SESSION_LOCKED` | lock screen | the lock screen |

## What the user sees

* **Login**: the clock and date on the plain desktop color, a box with the account's picture, its name, the
  password field and **Log in**. Enter or the button signs in. With more than one account the buttons beside
  the picture, Up/Down or Tab choose. Backspace deletes, Esc clears the field.
* **The bar at the bottom** shows the version, the input language and the network (and, while something
  records, the [privacy signs](privacy-indicator.md)); on the login and
  first-start screens its red power cell opens a menu with **Restart** and **Shut down** (both close the file
  system first). The lock screen has no power cell. Buttons act when the mouse button is released on them.
* **Too many wrong passwords**: the field and the button are disabled and the line under them counts down;
  nothing typed during the wait is kept.
* Accounts listed: ordinary users (uid >= 1000) from `/etc/passwd` whose `/etc/shadow` entry is not locked
  (`!`). **Never root**: the desktop runs as an ordinary user; root is for the serial console and ssh. The
  screen reads the list at boot, after a log out and, at most every 5 s, when it is used.
* **Account without a password**: the field takes nothing; Enter or **Log in** / **Unlock** signs in. Locking
  such a session hides the screen but protects nothing. Set a password with `passwd`. The exact rules are
  under "Accounts without a password" below.
* **Password length**: at most 63 bytes of UTF-8 (`USER_PASSWORD_MAX`), the same everywhere; see
  "Password length" below. The field shows one dot per character, as many as fit, and takes no more input
  once the limit is reached.
* **Wrong password**: "Wrong password" and a pause before the next attempt at that account: 1 s after the
  first two mistakes in a row, then 5, 10, 20, 40 and 60 s (never more). Mistakes are counted per account,
  and separately for the screens and for everything else that checks a password (`session_verify()`, `su`,
  `passwd`); see "The one password check" below. A correct password starts that account's count again;
  mistakes are also forgotten 15 minutes after the last one. The counts are not stored across a restart.
* After signing in, the apps named in the setting `session.autostart` are started as that user in their
  home folder (empty by default: a bare desktop). See "Settings the session
  reads" below for what the setting may hold. After them come the user's own "Login items" (below).
* The desktop ([desktop.md](desktop.md)) is started with every session before those apps, whatever the
  setting says, and started again if it ends while somebody is signed in.
* **Lock**: Leader+L or Ctrl+Alt+L. A clipboard item marked secret (a copied password) is removed; the rest
  of the clipboard stays. Only the signed-in user's password unlocks. No shut down or log out is
  offered there, and Ctrl+Alt+Backspace does nothing on the lock screen (it would let a passer-by destroy
  unsaved work).
* **A ringing alarm** takes the date's place on the lock screen; see "Ringing alarms" below.
* **Log out**: the top bar's menus, or Ctrl+Alt+Backspace on the desktop. The apps are asked first and the
  user is asked only if one stays open ([lifecycle.md](lifecycle.md)); `session logout` does not ask.
  Every window gets a close request; whatever is still open after 1.5 s is ended, the whole clipboard and
  the notification history are wiped, and the login screen returns with that user preselected.
* Colors come from the `UI_LIGHT_*` / `UI_DARK_*` palettes in `sdk/include/uitheme.h` and follow `ui.dark` and
  `ui.accent`; sizes are the `UI_LOGIN_*` values there.

### Ringing alarms

While the screen is locked and an alarm rings ([alarms.md](../system/alarms.md#alert-alarms)), the lock screen shows it
under the clock in the date's place: its title and its buttons, **Snooze** (when the entry has one) and
**Stop**. The entry's text under the title is not shown, and ordinary notifications are not shown at all
([notifications.md](notifications.md#alarms-on-the-lock-screen)). An alarm of an installed app carries a
second line with the app (`app:<name>`), because the app chooses the title.

* The buttons are for the **pointer of a person**: injected input is blocked while the session is locked, and
  no key reaches them, so typing always goes to the password field, which stays where it is (one row lower).
* A press counts from half a second after the buttons appear, so a click meant for what was there before
  does nothing.
* With more than one alarm ringing the oldest is shown; the next one follows when it is answered.
* The list is read at the lock and once a second while locked. The login screen (nobody signed in) shows none.

## Idle lock

The screen locks by itself after `session.idle_lock_min` minutes without input of a person: a key, a button, the
wheel or pointer motion from a device. **Injected input does not count** ([gui.md](../graphics/gui.md#injected-input-and-trusted-windows)).
The default is 10; 0 is never. System Settings > Privacy > "Lock screen after" sets it, as does `settings set` on the
console; sandboxed apps cannot write `session.` keys. The display server checks once a second; there is no task
or timer of its own. The time starts again at a sign-in and at an unlock.

`session_idle_inhibit(window, true)` (`include/session.h`; `C3_session_idle_inhibit`; from Rust
`sys::idle_inhibit`) holds the idle lock off while something is watched and not touched. Only system apps may
call it, not one that has restricted itself, and only for a window of their own or of a direct child. It is
dropped when the window is minimised or closed or its program ends, and it never stops a lock a person asks for.
While it holds, the whole time starts again from the moment it ends. Video uses it while a film plays
([video.md](../apps/video.md#14-reading-strangers-files)).

## First start

While no ordinary account can sign in and none is an administrator, the **Setup Assistant** takes the place of
the login screen (`gui/setup.c`). Its steps, in a card with Continue and Go Back (Enter and Esc): Hello; Region
(a list with a filter field); Keyboard; Network (what the system sees, nothing to set); Time Zone (the region's
main city is chosen beforehand); the account: full name, account name (made from the full name until one is
typed), password, repeat password and a hint; the computer's name ("Anna's MeoOS", written to
`/etc/hostname` as "Annas-MeoOS"); the look, light or dark; Done. An account name is `a-z`, `0-9`, `_` and `-`,
starting with a letter or `_`, not `root` or `admin`; a password has 6 to 63 bytes. One message at a time,
under the first field that is wrong. On Done the account is created as an administrator, gets its home folder
and is signed in; the hint is kept as the setting `user.hint.<name>` and shown after a wrong password at the
login screen; the region sets `system.region` and the 24-hour clock, the zone `time.zone` and `time.city`.
There is no other way to these steps, and they cannot come back while an administrator exists. An older disk
with only root gets them too; if root has a password there, the account step asks for it as well ("Root
password", counted like any attempt at the screen). An older disk with users but no administrator does not:
run `admin add <name>` on the serial console.

Started from the install stick (a live system: a kernel with `DISK_INTERNAL_GRANT` whose data is not on an
internal disk, `system_live()` in `include/disks.h`), there are no steps: the account `guest` (uid 1000, an
administrator, no password) is made at the first start and signed in by itself, and the Administrator window
asks for no password, only for the serial's end when installing (docs/system/installer-design.md). The installed
system never has it.

From the serial root console the same is done with `useradd <name>`, `passwd <name>`, `admin add <name>`.
For a signed-in desktop in tests, `useradd <name>` and `session login <name> -n` are enough. No account or
password is shipped.

## Administrators

Administrators are root and the members of the group `admin` (gid 10). `admin` lists them;
`admin add|remove <user>` changes the group. Rules, all in `kernel/users.c`:

* An account without a password cannot become an administrator, and an administrator's password cannot be
  removed.
* The last administrator cannot be removed or demoted while other ordinary accounts exist.
* **Who may change accounts.** A kernel task with uid 0 (serial console, ssh root shell, services) may do
  anything. Everybody else, every process whatever uid it runs as and every other shell, needs an
  administrator's consent to exactly that action on that name. Without it one may only change one's own
  password, with the current one. Root's password is changed by root alone.

### Consent

System Settings > Users (Users & Groups) adds and removes accounts and changes their type and password this
way; its own dialogs collect the name and the new password, and the administrator dialog follows. A new
account with its password and type is one consent (`user_create()`).

A program calls `session_admin_request(action, target)` (Rust `sys::admin_request()`). The display server
shows the **Administrator** dialog (`gui/admin.c`): the question, the administrator's name (filled in when
the signed-in user is one) and the password. The program never sees the password. Only real input devices
reach the dialog, everything else is under black at 50%, and a lock or log out cancels it. root's password
is not accepted here. Wrong attempts share the login screen's wait. A right password records a grant for the
calling task, that action and that name: good once, for 60 s (`SESSION_ADMIN_MS`), in this session. The
account calls use it up themselves; other code calls `session_admin_use()`. Actions: `user-add`,
`user-add-admin`, `user-delete`, `user-delete-data`, `user-password`, `user-name`, `user-picture`, `user-autologin`, `user-promote`, `user-demote`, `update-install`, `update-restart` (these two are worded by
the dialog; the update code does not ask for them yet), and `repo-add`, `repo-signers`, `repo-remove`,
`repo-install` ([repositories.md](../packages/repositories.md): their target is a digest), and `codecs-install`,
`codecs-remove` (the codec add-on, target `Media-codecs`), and `developer-on` (the [Developer switch](../security/sandbox-design.md#developer-tools), target the user's name), `pkg-install`, `pkg-remove` (target
`<digest> <name>`; only the name is shown).

`useradd`, `userdel`, `passwd <other>` and `admin` in a shell that is not root ask `Administrator:` and the
password on the terminal (an empty name means oneself). A locked account (as `useradd` leaves it) cannot set
its own password, also from a shell that `su` opened for it: an administrator runs `passwd <name>`.

**Limits.** The rules hold for the account calls. A process running as root could still write the account
files directly, so no app is started as root: the screen signs in ordinary users only.

`disk-erase` and `disk-install` (target from `disk_consent_target()`) are worded by the kernel from its own list of
disks, their button is red, `disk-install` also has a field for the last four characters of the serial number, and
`session_admin_approve()` refuses both ([disks-design.md](../system/disks-design.md#6-safety-rules)).

## What is enforced, and where

While the state is not `SESSION_ACTIVE` the display server

* draws only the shield (`session_draw`): no window, no top bar, no popup and no notification toast is
  composed, so nothing can be raised above it; windows created meanwhile stay hidden, and notifications
  posted meanwhile are in the history after unlocking (the history is cleared at log out);
* draws that shield at once: a frame that has to wait for the frame rate keeps its redraw request, so the
  desktop does not stay on the screen until the next change;
* gives every key, click, scroll and pointer move to `gui/session.c`: no `win_event` is queued for any
  window, key repeat included. Open menus, drags and pointer grabs are cancelled when the shield goes up,
  and the focused window gets `WIN_EV_FOCUS` (lost, then gained again at unlock);
* keeps the typed password in one static buffer in the display server, shows dots only, hands it to the
  `session` task for the check and wipes both copies with a loop the compiler cannot remove.

Passwords are verified by `user_check_password()` (`kernel/users.c`, PBKDF2-HMAC-SHA256 against
`/etc/shadow`): the same code as the console login, no second account store. The check runs in the `session`
task so the pointer keeps moving meanwhile.

The console login (`getty` on the serial port, ssh) is unchanged and independent: a shell there is not part
of the graphical session and survives a log out. A window opened from the console is shown once somebody is
signed in, and is closed by a log out like any other window.

### One session, and the order of a log out

There is one graphical session at a time: one signed-in user, or none. Only the login screen,
`session_login()` and `session_logout()` change it. A login on the serial console or over ssh, and `su`,
change nothing about it: `session_state()`, `session_uid()` and `session_user()` describe the user at the
screen only.

A log out from the screen asks the apps first, while the session is still active ([lifecycle.md](lifecycle.md)).
Then, and at once for `session logout`, it runs in this order:

1. `session_logout()`, in the caller's task with the display server's lock held: `SESSION_EV_LOGOUT` goes to
   every listener, one after the other (each returns before the next step); then the state becomes
   `SESSION_NONE`, the shield goes up ("Logging out...") and the call returns.
2. The `session` task calls `svc_session_end(uid)` and waits for it to return.
3. Every window gets `WIN_EV_CLOSE`; the apps have up to 1.5 s to end by themselves.
4. Tasks that still own a window, tasks the session started, and every other process that runs as the user
   (with or without a window, whoever started it; not for root, whose processes cannot be told from the
   system's own) are ended with `task_kill()`, the same call
   and the same rules as for everybody else (docs/kernel/overview.md). Two of its rules matter here. It refuses an
   essential system task (`init`, `gui`, `permd`, ...): those are not part of the session and keep running;
   if one of them still has a window open (the permission prompt), the display server closes that window
   instead. And it postpones the end of a task that is inside a kernel lock until the task leaves it, so
   the log out waits up to 1 s more for the tasks it ended to be gone.
5. `clip_wipe_secret()` and then `clip_clear()` (through `gui_clip_clear()`) wipe the clipboard,
   `notify_clear()` the notification history; the accounts are read again and the login screen accepts
   input.

What is wiped when:

| Moment | Wiped |
|---|---|
| Lock (`session_lock()`, after `SESSION_EV_LOCK`) | a clipboard item marked secret: `clip_wipe_secret()`. The typed-password buffer of the screen |
| Log out | the same call, then the whole clipboard (`clip_clear()`) and the notification history (`notify_clear()`) |
| A password was handed to the check, Esc, another account picked, wrong password | the typed-password buffer of the screen |

`clip_wipe_secret()` belongs to the clipboard (`include/clipboard.h`, docs/ui/text-input.md "Secrets"): it
zeroes and removes the item if it was copied as a secret, whoever copied it.

### Hooks for the service manager

```c
void svc_session_start(int uid);    /* include/session.h */
void svc_session_end(int uid);
```

`gui/session.c` holds weak definitions that do nothing; the service manager links in the real ones (no
registration call).

* `svc_session_start(uid)` is called once per session, after a sign-in on the screen or by
  `session_login()`, when the state is `SESSION_ACTIVE`, the home folders were checked and
  `SESSION_EV_LOGIN` was sent, and before the autostart program is started. It runs in the task that signs
  in (the `session` task, or the caller of `session_login()`).
* `svc_session_end(uid)` is called once per session at log out, at step 2 above: before any window is asked
  to close and before any task of the session is ended. It runs in the `session` task; `session_uid()`
  already answers -1 then, so use the argument.
* Neither is called at lock or unlock.
* Both run without the display server's lock and may block briefly. The log out waits for
  `svc_session_end()` without a time limit of its own: **it must return within 2 seconds**, or the screen
  stays at "Logging out...".

Session listeners (`session_subscribe()`, below) are the other way to follow the session. Kernel code can
subscribe too (the function must be in the system image), delivery is synchronous in the task that causes
the event, and `SESSION_EV_LOGOUT` arrives before anything is closed; but a listener runs under the display
server's lock and must not block, so it cannot wait for services to stop. That is what the hooks are for.

### Remote and automated access

Rules for anything that drives the screen from outside (a test harness, a developer agent over ssh, remote
control):

* **Input** is injected below the display server, as events of an input device, and takes the same path as
  a real keyboard and pointer. While the shield is up it is therefore captured by the login or lock screen
  like any other input. Nothing may queue a `win_event` for a window directly: `push_event()` is private to
  `gui/compositor.c`, and no console command or debug call does it.
* In `gui/compositor.c` every input event enters through `handle()`. The session shortcuts (Leader+L,
  Ctrl+Alt+L, Ctrl+Alt+Backspace) come from the table in `gui/hotkeys.c` (docs/ui/text-input.md, "Global
  shortcuts"), which `key_event()` asks first, and `shield_input()` is the one
  place where input is handed to `gui/session.c` (`session_key()`, `session_click()`, `session_hover()`)
  whenever `session_state() != SESSION_ACTIVE`. `SESSION_ACTIVE` is the only state in which windows get
  input. Injected events (`win_inject()`, docs/graphics/gui.md) are marked: `handle()` drops all of them while the
  session is not active, and injected log out, restart and shut down are refused (`input_may()`) while
  injected lock is allowed.
* **Screenshots** are taken from the composed frame (what is on the screen), never from a window's own
  buffer. While the shield is up a screenshot shows the login or lock screen. There is no screenshot call
  in the system today; QEMU's `screendump`, used by the tests, reads the frame buffer.
* **Nothing unlocks or signs in without the password.** The only exception is `session login <user> [-n]`
  on the console, a convenience for tests and scripts: `session_login()` refuses a caller that is not root
  (uid 0), and works only while nobody is signed in, so it cannot unlock a locked session or replace the
  signed-in user. Root on the console can read and change everything anyway. A remote agent must not expose
  it to its own callers.
* To check a password a program calls `session_verify()` (rate-limited); to learn who is at the screen,
  `session_state()`, `session_uid()` and `session_user()`; to follow changes, `session_subscribe()`.

### Settings the session reads

Settings are shared, and an app that holds the permission to change system settings can write them. The
session code therefore trusts none of them:

| Key | Read by | Written by | What a hostile value can do |
|---|---|---|---|
| `session.autostart` | `autostart()` in `gui/session.c`, after a sign-in | nobody in the system; the owner with `settings set` | nothing: see below |
| `session.last_user` | `read_users()`: which account the login screen preselects | `gui/session.c` at every sign-in (`do_auth()` in the `session` task, `session_login()` in the root caller's task) | preselect another account that can sign in anyway. It never skips the password and never selects an account that is not in the list |
| `ui.dark`, `menubar.clock24`, `input.method` | the drawing code | System Settings | change colors and the clock format |

The Editor was called TextEdit, so the name `textedit`, here or in the login items file, starts `editor`
(`current_name()` in `gui/session.c`).

`session.autostart` is a list of at most 8 names separated by commas, not a command line (a string setting
holds 47 bytes, so the names have to be short ones). An entry is
started only if it is the plain name (letters, digits, `-`, `_`, at most 23 bytes) of a program in the
read-only system image (`/system/apps`, `sysimg_find()`) that no shell command of the same name hides.
So no shell command (`reboot`), no installed package, no path, no argument and no character with a
meaning to the shell gets through. Such an entry is skipped with a line in the kernel log that names its
position only ("[session] autostart: entry 2 skipped (not an app of the system)"), and the sign-in
continues; a ninth entry and what follows are skipped as well. Each accepted app is started by its name
alone, as the signed-in user: a new task with that user's uid and gid and the home folder as its working
directory becomes the process; it inherits no open file from the session and gets its identity (system
app or not) from where the program was loaded. Nothing waits for it.

Apart from the login items below, the session runs or opens nothing that an app can name: the Start menu holds
a fixed table, the home folder comes from `/etc/passwd` (root only), and no environment value is read.
A sandboxed app can neither read nor change the `session.*` settings (`sbx_setting_key_ok()`,
docs/security/sandbox-design.md); system apps and the shell can.

### Login items

`<home>/.login-items` lists the apps that one user's session starts again after signing in, one program name per
line. An app adds and removes its own name (today only Sticky Notes,
[notes.md](../apps/notes.md#the-sticky-notes-app); `rust/c3apps/src/loginitems/`, which writes through
`.login-items.tmp` and a rename). `login_items()` in `gui/session.c` runs right after `autostart()`, so after the
autostarted apps: each name is started as `<name> --restore`, with no other argument, as the signed-in user in their home
folder. It runs once per sign-in, never on an unlock, and not for `session login <user> -n`. Nothing waits for
the started programs.

Both lists belong to the sign-in that started them (a lock and unlock keep it). If it ends while they are being
worked through, the rest is not started, and a program that was being started at that moment is ended, so one
user's items never run in another user's session.

The file is the user's to write, so it is not trusted:

* It is read only if it is a plain file owned by the signed-in user and at most 512 bytes long; the file system
  has no symbolic links. Otherwise the whole file is ignored.
* A name passes the same test as an entry of `session.autostart` (above). Anything else is skipped and logged by
  its position ("[session] login items: entry 2 skipped (not an app of the system)").
* At most 8 different names are started; a repeated one is started once. A name that is also in
  `session.autostart` was started from there (without `--restore`) and is not started again: two copies of an
  app that keeps one instance, such as Sticky Notes, would end each other.

A sandboxed app can neither read nor write it (a hidden entry at the top of the home folder,
[sandbox-design.md](../security/sandbox-design.md#path-rule)); system apps, the shell and the user can.

### Accounts without a password

An account whose `/etc/shadow` field is empty (root on a fresh disk) is open to the person in front of the
machine and to nobody else:

| Way in | Account without a password |
|---|---|
| Login screen, lock screen | signs in and unlocks with Enter or a click. Needed for the first boot |
| Serial console (`getty`) | logs in without a question and prints a warning. The automated tests rely on it |
| `session login` (root on the console) | as for every account: no password is involved |
| `session_verify()` / `sys::verify_password()` | always `SESSION_PW_WRONG`, whatever is supplied (the empty string too); it takes as long as a real check and counts as a failed attempt |
| ssh | refused (`net/sshd_auth.c`) |
| `su` by a user who is not root | refused, with a hint to set a password on the console (`shell/cmd_user.c`) |

So "no password" is never a credential that a program or a remote peer can present: everything that
authenticates through a call fails for such an account. Listeners get no key for it: its sign-in and unlock
events carry `key == NULL` (there is no password to derive one from), and a vault cannot be opened by them.

### Password length

`USER_PASSWORD_MAX` in `include/users.h` is the one limit: 63 bytes of UTF-8, not counting the terminating
0 (buffers are `USER_PASSWORD_MAX + 1`). Rust mirrors it as `sys::USER_PASSWORD_MAX`; the test script
compares the two.

| Place | Behaviour |
|---|---|
| `user_set_password()`, `user_change_password()` | a longer password is refused whole with `VE_INVAL`, never cut short |
| `user_check_password()`, `session_verify()` | a longer password is wrong, without being hashed |
| Login and lock screen | the field takes whole characters up to the limit and ignores further input |
| Console `login`, `su`, `passwd` | read one byte more than the limit, so a longer entry is refused (`passwd`: "the password is too long") instead of being cut to something that fits |
| ssh password login | a longer password fails (`net/sshd.c`) |
| System Settings, Users & Groups | "The password is too long (63 bytes at most)" |

A password set before this limit existed is not affected if it could be typed at all: every place that
reads a password already stopped at 63 bytes. Only the kernel call and System Settings accepted more, and
such a password could not be entered anywhere. The serial console reads printable ASCII only, so a password
with other characters works on the screens and over ssh but not there.

### Known weak points

* **Memory isolation.** Apps are processes and cannot read the session state, the password buffer or the keys.
* **"System code only" for listeners is a range check** of the function's address, not an identity check
  (see Session events).
* **Root's background processes outlive root's log out.** Log out ends every process of an ordinary user.
  For root it ends only what owns a window or was started by the session, because the system's own
  processes run as root too. Console and ssh shells (kernel tasks) are never ended; a program running in
  one as the user who logs out is.
* **Any caller can make an account wait outside the screens**: wrong attempts through `session_verify()`,
  `su` or `passwd` share one count per account (up to 60 s between attempts). The screens count apart and
  are not affected, and neither are other accounts, unless somebody fills the table of 8 names with
  attempts at made-up names: names without a place then share one count until places are free again
  (15 minutes after their last attempt).
* **The source is the caller's word.** Inside one kernel image nothing stops code from naming the screen as
  its source; it becomes a real boundary with the system-call gate of the process work.
* **The ssh and serial logins do not use these counts.** They call `user_check_password()` directly; ssh
  has its own limit per address (`sshd_lockout_fail()` in `net/sshd_auth.c`), the serial `login` only
  pauses 1.5 s after a mistake.
* **The retry counters live in memory**: a restart clears them. The cost of a guess is then the password
  hash alone.
* **The session key has a fixed salt** (label and user name) and 5000 rounds, so it must not be used as a
  storage key directly (see "The key handed over").
* **An account without a password** signs in and unlocks with one click.
* `session login` (root on the console) signs anybody in without a password by design.

## API (`include/session.h`)

```c
int session_state(void);                 /* SESSION_NONE, SESSION_ACTIVE, SESSION_LOCKED */
int session_uid(void);                   /* signed-in user, or -1 */
int session_user(struct user *out);      /* name, uid, gid, home of the signed-in user; 0 or -1 */
int session_lock(void);                  /* 0; -1 when nobody is signed in */
int session_logout(void);                /* 0; -1: nobody signed in, or caller is neither that user nor root */
int session_login(const char *user, int autostart);   /* root only, no password: console, scripts, tests */
int session_verify(const char *user, const char *password, int *wait_s);
```

`session_lock()` and `session_logout()` return at once and may be called from any task, the display server's
own menus included. **For the top bar's power menu:** call `session_lock()` for "Lock" and `session_logout()`
to log out without asking the apps first. The menus call `ending_request()` instead (`gui/ending.c`,
[lifecycle.md](lifecycle.md)), which ends in `session_logout()`.

Rust (`rust/c3apps/src/sys.rs`): `sys::lock_screen()`, `sys::log_out()`, `sys::session_status()`,
`sys::lock_count()`, `sys::verify_password(user, password)`, `sys::change_password(user, old, new)`; the event type `sys::WIN_EV_SESSION`.

### Changing your own password

`session_change_password(user, old, new, &wait)` (Rust: `sys::change_password()`) changes the password of
the account the caller runs as. The old password goes through `user_verify_password()`, with the shared count
and wait; an account without a password takes an empty old one, as `passwd` does. Listeners get
`SESSION_EV_PASSWORD` with both derived keys. Another account's password cannot be changed this way; doing
that needs an administrator's consent (above). The call behind
`settings::set_password()` (`C3_sys_ctl`) sets another account's password and needs an administrator's consent.

### System calls for apps (processes)

Apps are processes and reach the session only through these calls (`sdk/include/session_syscall.h`, handlers in
`kernel/session_sys.c`, wrappers with the kernel's names in `sdk/user/lib/session.c`). The block 0x10C0-0x10CF
belongs to the session. **No call signs in or unlocks.**

| Number | Call | Who may | Result |
|---|---|---|---|
| 0x10C0 | `C3_session_state()` | every app | state in the low 8 bits (`SESSION_STATE(v)`), lock count above (`SESSION_LOCKS(v)`), read together; says nothing about the user |
| 0x10C1 | `C3_session_verify(user, password, &wait)` | system apps with the "system" permission; a caller who is not root only for the account it runs as (`-EACCES` otherwise) | 0 right, 1 wrong, 2 wait; a password longer than `USER_PASSWORD_MAX` or a bad pointer is refused (`-EINVAL`); the kernel's copy is wiped on every path |
| 0x10C2 | `C3_session_admin(action, target)` | system apps with the "system" permission | 0 granted, 1 cancelled, 2 refused; blocks until the dialog is answered |
| 0x10C3 | `C3_session_lock()` | system apps with the "system" permission | 0 |
| 0x10C4 | `C3_session_logout()` | system apps with the "system" permission; the session's own user or root | 0 |
| 0x10C5 | `C3_session_password(user, old, new, &wait)` | system apps with the "system" permission; only the account the caller runs as, root included | 0 changed, 1 wrong old password, 2 wait, 3 refused (another or a locked account), 4 new password shorter than `USER_PASSWORD_MIN` or longer than allowed, 5 failed; the kernel's copies are wiped |

Wrappers: `session_state()`, `session_lock_count()`, `session_lock()`, `session_logout()`,
`session_verify()` behave as their kernel namesakes (`session_verify()` answers `SESSION_PW_WRONG` when the
caller may not ask). `session_uid()`, `session_user()`, `session_login()` and `session_subscribe()` do not
exist for processes.

**Lock count and `WIN_EV_SESSION`.** When the screen locks or unlocks, every window gets one
`WIN_EV_SESSION` event (`sdk/include/win.h`): `key` is the new state, every other field 0. It is the only event
queued while the session is not active, it is not sent at log out, and it is a hint: a full queue drops it.
What cannot be missed is the count: `session_lock_count()` goes up by one at every lock. **An app that holds
secrets remembers the count and compares it after every wake-up; when it has changed, it wipes them.**
Anything that must be safe while the screen is locked checks `session_state()` where it is enforced (in the
kernel or a service), never only in the app.

Console: `session` (state and user), `session lock`, `session logout`, and for root `session login <user> [-n]`
(sign in without the password; `-n` skips the autostart programs and the login items) and `session events &` (log the events below
to the kernel log). Of a key only a 16-bit tag is printed: a hash of the key and a random value made at
first use and never shown, so equal keys give equal tags until the next restart, and the log cannot be used
to test password guesses.

Tests and scripts that start GUI apps from the console must run `useradd <name>` and `session login <name> -n` first; without a
session their windows exist but stay hidden behind the login screen.

**Is the screen locked?** Code that wants to show a dialog (a permission prompt, for example) checks
`session_state() == SESSION_ACTIVE` first. A window created while the shield is up is not an error, but it is
neither drawn nor given input until the user is back; to show something right after that, subscribe to
`SESSION_EV_UNLOCK` and `SESSION_EV_LOGIN` (below) or poll `session_state()`.

### Changing the account files

`/etc/passwd`, `/etc/shadow`, `/etc/group` and `/etc/nextuid` are changed only by `kernel/users.c`, under one
lock (`db_lock`, a recursive mutex) that is held across reading the old content, choosing the uid and
replacing the files. Two tasks that add, remove or change accounts at the same time therefore cannot lose
one of the changes or get the same uid.

* Every file is replaced by writing `<file>.new` and renaming it, never changed in place: a power cut leaves
  the old file or the new one, whole. Readers take `db_lock` as well, because the file system may reuse the
  blocks of a replaced file while another task still reads it. A file that exists but cannot be read is an
  error: it is never rewritten as if it were empty.
* An operation on several files stops in a usable state wherever it is cut off. Adding: the uid counter,
  then the shadow and group lines, `/etc/passwd` last, so the account exists only when it is complete; a
  leftover line belongs to nobody and is replaced by the next `useradd` of that name. Removing: the uid
  counter, then `/etc/passwd`, then the other two.
* The password hash is computed before the lock is taken; under the lock the account is looked up again
  (it may be gone, or be another account of that name) before `/etc/shadow` is written. Checking a
  password hashes without a lock too; if the account was removed or replaced meanwhile the answer is "wrong"
  and no attempt is recorded. An old, cheaper hash is replaced only if the line has not changed since.
* Lock order: `db_lock` before the file system's lock, never with interrupts masked, never together with
  the display server's lock. Hooks and listeners (`user_removed_hook`, `user_password_hook`,
  `user_secrets_remove()`) are called after it is released. The table of wrong attempts has its own lock
  (`verify_lock`), which may be taken while the display server's lock is held and never holds a file
  system call.

### Account pictures

An account's picture is a number: 0, the default, is the first letter of its name on a color (pink or blue,
in turn by uid); 1 to `AVATAR_COUNT` (`sdk/include/avatar.h`) is a built-in picture: cat, paw, fish, yarn, moon,
hills, leaf, flower, cup, planet; the number after them is an image of one's own. The login and lock screens show it at 48 px, the Users page of System
Settings at 48 and 16 px. The first-start screen shows the system's logo.

* **Stored** in `/etc/avatars`, one `name:number` line for each account that chose one: outside the home, so
  the login screen can read it before anybody signs in. Readable by all, written by `user_set_picture()`
  only (`kernel/users.c`). Removing the account removes its line.
* **Consent**: one's own picture needs none; another account's needs an administrator ("user-picture").
* **One's own image** (number `AVATAR_OWN`): the "+" square of "Picture for &lt;name&gt;" opens the file chooser
  ([ui-guide.md](ui-guide.md)); once one is stored it takes that square, and pressing it while it is chosen
  opens the chooser again. System Settings does not decode the file: a helper without file rights does
  (`prefs --previews`, [images.md](../apps/images.md#previews-thumbs)). Its middle square, scaled to 48 px, is handed
  to `user_set_picture_image()`, which stores those 9216 bytes in `/etc/avatar.<name>`. Files over 16 MB,
  folders, devices and files that do not decode are refused. The login and lock screens draw the stored
  pixels only; no image file is decoded by them, the display server or the kernel. There is no image chooser
  on the login screen.
* **The built-in pictures** are generated: `sdk/tools/genavatars.py` (needs Pillow) turns
  `sdk/gui/avatars/<name>-48.png` and `-16.png` into `sdk/lib/avatars.c`; commit both.

### Home folders

```
<home>/                 from /etc/passwd: /root, /home/<name>
    Documents/  Downloads/  Desktop/  Music/  Pictures/  Videos/
```

The file system has no symbolic links today. `user_home_ensure()` runs as root inside a folder the user
owns, so with a file system that has links (ext4 is planned) it must not follow one: it needs a no-follow
check before it creates anything, which the kernel does not offer yet. Until then the gap is closed only by
the absence of links.

`int user_home_ensure(const struct user *u)` (`kernel/users.c`, `include/users.h`) creates whatever of these
(the home itself included) is missing, owned by the user, mode 0700, and never changes anything that exists (owner, mode and
content of an existing folder stay as they are; a file in the place of a folder is left alone). It returns 0
when all of them are directories afterwards, otherwise a mask of the ones that are not: `USER_HOME_ROOT` (1),
`USER_HOME_DOCUMENTS` (2), `USER_HOME_DOWNLOADS` (4), `USER_HOME_DESKTOP` (8), `USER_HOME_MUSIC` (16),
`USER_HOME_PICTURES` (32), `USER_HOME_VIDEOS` (64); without the home itself the result is 127. A folder that
was deleted is made again at the next sign-in. It is called by `user_add()` and at every sign-in on the screen (also `session login`); a
failure there is logged (`[session] home folders of ... are incomplete`) and the sign-in goes on, with `/`
as working directory if the home is missing. `user_at()` in `include/users.h` lists the accounts. Signing in
sets no environment for the apps it starts: they get the user's uid, gid and the home as working directory.

### Accounts and uids

Accounts live in `/etc/passwd`, `/etc/shadow` and `/etc/group` (`kernel/users.c`, `include/users.h`).

```c
int user_add(const char *name, struct user *out);            /* new account, locked until passwd; makes the home */
int user_delete(const char *name, bool delete_secrets);      /* remove the account; see below */
void user_secrets_remove(int uid);                           /* defined by the code that keeps them (KeyApp) */
int user_del(const char *name);                              /* user_delete(name, false) */
int user_at(int index, struct user *u);                      /* list the accounts */
```

**A uid is never reused.** A new account gets the lowest uid that no account ever had, so it cannot meet
what a deleted account left behind under its uid (files, per-user app data such as a key vault). Ordinary
accounts use 1000 to 65533; the group id equals the uid.

* The file `/etc/nextuid` (mode 0644, next to the account files, on the writable data partition) holds one
  decimal number and a newline: the lowest uid never given out.
* `user_add()` takes the larger of that number and (highest uid in `/etc/passwd` + 1), writes the number
  plus one back, and only then adds the account. A power cut in between skips a uid and never repeats one.
  The file is replaced through a temporary file and a rename.
* `user_delete()` stores the counter before it removes the account, so deleting the account with the
  highest uid does not free it, even when the file was missing until then.
* A missing, empty or malformed file, or a number that is too low or out of range, is ignored: the highest
  existing uid decides, and the next `user_add()` or `user_delete()` writes a good file again. A valid
  number is never lowered. Accounts added to `/etc/passwd` by hand with a higher uid move the counter past
  them. Existing accounts are never renumbered.
* When no uid is left, or the counter cannot be written (full or read-only disk), `user_add()` fails with
  `VE_NOSPC` (or the write error) and creates nothing. There is no call that creates an account with a
  chosen uid.
* **The one limit:** if `/etc/nextuid` is lost *and* every account with a higher uid than the deleted one is
  gone too, the old uid cannot be known and will be given out again.

**Removing an account.** `user_delete()` removes the three database lines and nothing else: the home folder
stays (`userdel` says so), and the account code deletes no app data. After the account is gone it

1. calls `user_removed_hook`, which `gui/session.c` sends to listeners as `SESSION_EV_USER_REMOVED` with the
   uid, the name and `delete_secrets` (see Session events), so that a running system app can lock itself or
   clean up; then
2. only when `delete_secrets` is true, calls `void user_secrets_remove(int uid)` exactly once, in the task
   that deletes the account. `kernel/users.c` holds a weak definition that does nothing; the app that keeps
   secrets per user (a key vault) links in the real one. No path of any app is named in the account code.

`delete_secrets` is false unless the caller asks for it:

| Caller | `delete_secrets` |
|---|---|
| `user_del(name)` | false |
| console `userdel <name>` | false |
| console `userdel --delete-secrets <name>` | true |
| apps: `sys_user_delete(name, delete_secrets)` in `kernel/settings.c` (root only), Rust `settings::delete_user(name, delete_secrets)` | as passed |

System Settings can add users and set passwords but has no way to delete a user yet, so nothing with a
screen passes true. **Planned:** a deletion dialog in System Settings with a checkbox "Also delete this
user's saved passwords", unchecked by default, that passes its value to `settings::delete_user()`.

A listener must be subscribed when the account is removed; the event is not replayed, so an app that was
not running should compare its data with the accounts when it starts.

### The one password check

```c
int user_verify_password(const char *name, const char *password, int source, int *wait_s);   /* include/users.h */
int user_verify_wait(const char *name, int source);
```

Everything that asks "is this the password of that account" calls `user_verify_password()` in
`kernel/users.c`, and the wait after wrong attempts is inside it, so no caller can leave it out and nobody
gets around it by asking through another caller. It answers `USER_VERIFY_OK` (0), `USER_VERIFY_WRONG` (-1)
or `USER_VERIFY_WAIT` (-2: nothing was checked; `wait_s` = seconds until the next attempt is allowed).

* **Counted per account name and per source.** `USER_VERIFY_SCREEN` is the login and lock screen
  (`do_auth()` in `gui/session.c`) and nothing else; `USER_VERIFY_OTHER` is every other caller:
  `session_verify()`, `su` and `passwd` for a caller who is not root, apps. A program that fails on purpose
  therefore cannot make the person at the screen wait, and one account's mistakes do not delay another.
* **Schedule**: 1 s after the first two wrong attempts in a row, then 5, 10, 20, 40 and 60 s (never more).
  A correct password starts the count of that account and source again and nothing else does: not another
  caller, not locking, not logging out. Attempts are forgotten 15 minutes after the last one, and by a
  restart.
* **Names that do not exist** are counted exactly like accounts, by name, and get the same answer after the
  same work (`user_check_dummy()`), as do locked accounts and accounts without a password. Neither the
  reply, the time nor a wait tells whether a name exists.
* **Fixed table**: `USER_VERIFY_SLOTS` (8) names per source, plus one shared place. A name that finds no
  free place is counted in the shared one; a place goes to another name only when its attempts are
  forgotten, so a count that still matters is never pushed out.
* One check per source runs at a time; a call made meanwhile returns `USER_VERIFY_WAIT` with 1 s. The call
  takes as long as the hash and runs in the calling task. It keeps no copy of the password; the caller
  wipes its own.

Who still calls the bare `user_check_password()`, which has no wait:

| Caller | Why |
|---|---|
| `user_verify_password()` itself | it is the check inside the wait |
| `sshd_auth_password()` in `net/sshd_auth.c` | ssh limits attempts per address and delays every answer; unchanged |
| `login()` in `shell/cmd_user.c` (serial console `getty`) | the person at the console; pauses 1.5 s after a mistake; unchanged, the automated tests log in there |

### Checking the account password from an app

`session_verify(user, password, &wait)` is `user_verify_password()` with the source `USER_VERIFY_OTHER`
(`SESSION_PW_OK`, `SESSION_PW_WRONG` and `SESSION_PW_WAIT` are the same three values). The caller wipes its
own copy of the password (`sys::verify_password` wipes the copy it makes). `wait_s` may be NULL. An account
without a password, a locked one and an unknown name never verify (see "Accounts without a password").

Rust: `sys::verify_password(user: &str, password: &str) -> PasswordCheck` with `PasswordCheck::Ok`, `Wrong`
and `Wait(seconds)`. Code that hands a password to a C call makes its copy with `sys::secret_z()` and
clears it with `sys::wipe()` (as `sys::verify_password` and `settings::set_password` do).

### Session events

```c
struct session_event {
    int type;                   /* SESSION_EV_* */
    int uid;
    const uint8_t *key;         /* 32 bytes, or NULL */
    const uint8_t *old_key;     /* 32 bytes, or NULL */
    const char *name;           /* SESSION_EV_USER_REMOVED: the removed account's name, else NULL */
    int delete_secrets;         /* SESSION_EV_USER_REMOVED: 1 = also delete the user's stored secrets, else 0 */
};
typedef void (*session_listener)(const struct session_event *ev, void *arg);
int  session_subscribe(session_listener fn, void *arg);     /* 0; -1: table full (4) or not system code */
void session_unsubscribe(session_listener fn, void *arg);
```

| `type` | Sent | `uid` | `key` | `old_key` |
|---|---|---|---|---|
| `SESSION_EV_LOGIN` (1) | after the session is active, before the autostart program is started | session user | from the typed password, or NULL | NULL |
| `SESSION_EV_LOCK` (2) | inside `session_lock()`, **before** the state becomes locked and before the lock screen is drawn | session user | NULL | NULL |
| `SESSION_EV_UNLOCK` (3) | after the state is active again | session user | from the typed password, or NULL | NULL |
| `SESSION_EV_LOGOUT` (4) | inside `session_logout()`, **before** the state changes and before any app is asked to close | session user | NULL | NULL |
| `SESSION_EV_PASSWORD` (5) | after `/etc/shadow` holds the new password | the account changed | from the new password (NULL: password removed) | from the old password, or NULL if it was not given |
| `SESSION_EV_USER_REMOVED` (6) | after the account is gone from `/etc/passwd`, `/etc/shadow` and `/etc/group` | the removed account | NULL | NULL |

`SESSION_EV_USER_REMOVED` also carries `name` and `delete_secrets`; both are unused (NULL, 0) in the other
events. Listeners are for code inside the kernel image only (`session_subscribe(fn, arg)` from C): a
process cannot be called back by the kernel. Processes follow the session with `WIN_EV_SESSION` and the
system calls above; they get no key. (KeyApp follows the lock with the count,
[keyapp-design.md](../security/keyapp-design.md); how a vault app in a process would receive a key derived from the password
is not built: **Planned**.)

Rules for a listener:

* It is called synchronously in the task that causes the event, with the display server's lock held: be
  short, never block or wait, touch only memory that outlives your app (statics). Wiping or
  copying a 32-byte key is the intended use; do the slow work in your own task afterwards.
* `key`, `old_key` and `name` are valid only during the call; the keys are wiped when the last listener has
  returned.
* Only functions inside the read-only system image (`_text_start`..`_text_end`) are accepted. A listener is
  dropped when the task that subscribed ends, so a system app that wants `LOGIN` must be running before the
  user signs in (as a service), otherwise it falls back to `session_verify()`.

### The key handed over (never the password)

```
key = PBKDF2-HMAC-SHA256(password, salt = "c3os.session-key.v1" || 0x00 || <user name>, 5000 rounds), 32 bytes
```

(`SESSION_KEY_LEN`, `SESSION_KEY_ITER`.) The label and name make it unrelated to the account hash, which
uses a random salt. It is derived only when a listener exists, from the password that was just verified, and
is `NULL` when no password was typed (account without password, `session login`). The same password gives the
same key at login, unlock and as `old_key`/`key` of a password change, so a vault can wrap its master key
with it. Because the salt is not random, a vault should run its own KDF (KeyApp: Argon2id with the vault's
salt) over this key before using it; that is also what makes offline guessing against the vault file costly.

What "system apps only" means today: every program on ARM64 is linked into the read-only system image, and
the subscribe check refuses code loaded elsewhere. There is no memory isolation between tasks yet, so this is
not protection against hostile code inside the image. When apps become EL0 processes (docs/kernel/syscall-design.md)
the delivery must move to a syscall that checks the caller is a `/system` binary.

### Password changes

`user_change_password(name, old_password_or_NULL, new_password)` in `kernel/users.c` sets the password and
then calls `user_password_hook`, which `gui/session.c` uses to send `SESSION_EV_PASSWORD`. Anything that
changes a password on behalf of a user must call it instead of `user_set_password()` and pass the old
password when it has just verified it. The console `passwd` does. The Users page of System Settings
(`settings::set_password` in `rust/c3apps/src/settings.rs`) calls it without the old password, because the
page does not ask for it. When the old password is not given (that page, or root setting another user's
password on the console) `old_key` is NULL, and a vault wrapped with the old key cannot be re-wrapped.

## Testing

```sh
make BUILD=build-arm64
python3 tools/session-test.py                    # 140 checks; --shots docs/screenshots rewrites the pictures
```

The script boots QEMU headless with its own disk image (`build-arm64/session-test-disk.img`) and TCP ports
52400/52401 (`--port`), types and clicks through QMP and checks the result on the serial console: wrong and
correct passwords on both screens, the retry delay and that signing in to another account does not reset
it, that keys and clicks reach no app while locked (a file saved by Editor is compared), that
Ctrl+Alt+Backspace does not end a locked session, that a window opened while locked changes no pixel and
gets no key, that a lock right after a frame and an idle lock among frames still draw the lock screen, log out by shortcut and by API, a second user whose apps run under their uid, the events and
keys, the home folders (created with owner and mode checked by `stat`, never changed when present,
recreated at sign-in), that the serial login still works, and that uids are not reused (after a delete,
after a restart, with a missing, corrupt or too low counter file, and when no uid is left). For the last
part it builds a second image in `build-arm64-hooks` with `EXTRA_SRCS=tools/session-test-hooks.c`: a
test-only `user_secrets_remove()`, `svc_session_start()` and `svc_session_end()` that log their calls, a
and a console command `sessiontest` for calls that have none (`session_verify()`, putting a secret or a
plain item on the clipboard). With it the script checks `session_verify()`, that its count does not delay the
screen or another account and that `passwd` has to wait after wrong attempts made through
`session_verify()`, the autostart list (bad entries skipped, sign-in goes on), the login items (bad entries, more than 8, a file that is not
the user's or too long, `-n`, no second start at an unlock), the session system calls from a process, that
accounts added by two tasks at once all arrive with different uids and whole files, an account without a password (in at the screen, refused by `session_verify()`, no key), the
password length limit (set, screen, serial console, `session_verify()`; one byte more refused), that the
secret clipboard item is wiped at lock and at log out, and that `userdel` does not call the first and `userdel --delete-secrets` calls it once, after the
account is gone, and that the service hooks are called once per session, the end hook while the session's
apps still run, and never at lock or unlock. QEMU needs `-device virtio-rng-device`:
without entropy `passwd` refuses to make a salt.

Not covered by the script: the 15-minute forgetting of mistakes, Restart / Shut Down on the login screen,
a log out while an essential task has a window open, and the password limit over ssh and in System
Settings.
