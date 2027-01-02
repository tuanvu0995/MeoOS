# System settings

One registry for the whole system (`sdk/include/settings.h`, `kernel/settings.c`): typed key/value pairs
(`group.name`), shared by every app, saved in `/etc/settings.conf` on the data partition (owned by root, mode
0600: only the kernel's settings code reads and writes the file, apps use the settings calls), with a version
counter that changes on every change, so apps and the display server notice at once.

| Key | Type / range | Effect |
|---|---|---|
| `ui.dark` | bool | dark window frames, menus and c3ui apps |
| `ui.accent` | 0-6 | accent color (pink, blue, teal, green, yellow, red, graphite): menu highlight, buttons, focus |
| `ui.wallpaper` | 0-4 | no effect and offered nowhere; the desktop uses `desktop.wallpaper` |
| `keyboard.leader_alt` | bool, off | Alt is the Leader key and the logo key is Alt ([text-input.md](../ui/text-input.md#global-shortcuts)) |
| `keyboard.repeat` | bool, default on | a held key repeats |
| `keyboard.repeat_delay_ms`, `keyboard.repeat_rate` | 200-2000 (default 400), 2-50 characters a second (default 30) | how long a key is held before it repeats, and how often it then does |
| `keyboard.caps_lock` | 0-3, default 0 | what the Caps Lock key does: Caps Lock, Ctrl, Esc, nothing |
| `keyboard.shortcuts` | string, default empty | the system's shortcuts that were given other keys ([text-input.md](../ui/text-input.md#other-keys-for-a-shortcut)) |
| `keyboard.fn_keys` | bool, off | an Apple keyboard's F1-F12 are plain function keys and Fn gives brightness, media and sound; off, the other way round ([usb.md](../drivers/usb.md)) |
| `trackpad.speed`, `trackpad.natural_scroll`, `trackpad.tap` | 25-400, bool on, bool on | multitouch trackpads ([pointer.md](../ui/pointer.md#trackpads)) |
| `fs.writeback` | bool, default off | `write()` is kept in memory for a while ([vfs-and-senfs.md](../kernel/vfs-and-senfs.md#write-back-the-caches-side)) |
| `fs.writeback.off` | string, default empty | mount points whose volumes do not do that, `:` between them |
| `cpu.idle` | `auto` (default), `deep`, `light` | how idle cores wait: deep idle where tried, always, or never ([cpu-power.md](../platforms/cpu-power.md#deep-idle-and-cpuidle)) |
| `ui.animations` | bool, default on | window transitions and the dock icon of a starting app, drawn by the CPU where no composer draws the screen ([animations.md](../ui/animations.md)) |
| `capture.mode`, `capture.save`, `capture.timer`, `capture.area` | 0-2, 0-1, 0/3/10, `x,y,w,h` | what the Capture app was last set to ([capture-design.md](../apps/capture-design.md)) |
| `menubar.clock24` | bool | 24-hour or AM/PM clock |
| `menubar.show_memory` | bool | memory figure in the menu bar |
| `dock.edge`, `dock.size`, `dock.hide` | 0-2, 0-1, 0-2, default 1 | the dock's edge, icon size and when it hides ([dock.md](../ui/dock.md#settings)) |
| `dock.apps` | app ids, comma separated | the apps kept in the dock |
| `session.idle_lock_min` | 0-240, default 10 | minutes without input of a person before the screen locks, 0 = never ([login-lock.md](../ui/login-lock.md#idle-lock)) |
| `session.autostart` | up to 8 app names, comma separated | apps of the system image started after signing in on the screen, by name only: no arguments, no paths, no shell (default empty: nothing). Other entries are skipped; see [login-lock.md](../ui/login-lock.md) |
| `session.last_user` | name | written at sign-in; the login screen preselects this account |
| `time.zone` | a zone name (`Europe/Berlin`), or `+HH:MM`, `-HH:MM`, `UTC` | writes `/etc/timezone` and reloads it (all time displays follow) |
| `time.auto` | bool, on | "Set time automatically": `timesync` sets the clock from the time server; switching it on asks at once ([time.md](time.md#set-time-automatically)) |
| `time.city` | a city of the zone table, or empty | only remembers which city of the zone was chosen in System Settings |
| `sound.output.volume`, `sound.output.mute`, `sound.output.balance`, `sound.input.volume`, `sound.alert.volume`, `sound.input.device`, `sound.output.device`, `sound.output.hdmi` | 0-100, bool, -50..50, 0-100, 0-100, `auto` or `test`, `auto`, `speakers`, `headphones` or `monitor`, bool | only in a build with `AUDIO=1`: [audio-design.md](audio-design.md#settings). The output volume is 30 while none has been saved; the last one set is kept over a restart |
| `desktop.icon_size` | 0-2, default 0 | size of the desktop's icons: small, normal, large ([desktop.md](../ui/desktop.md)) |
| `desktop.show_icons` | bool, on | off: the desktop shows no icons |
| `desktop.sort` | 0-2, default 0 | the order last chosen on the desktop: name, type, size |
| `desktop.wallpaper` | 0-5, default 0 | Hills, Sea, Peaks, Moss, none, the user's own file |
| `desktop.wallpaper_position` | 0-2, default 0 | Fill, Fit, Centre |
| `desktop.wallpaper_own` | number | written by `set_wallpaper`: goes up when another picture is taken |
| `files.show_hidden` | bool, off | Files lists names that begin with a dot, faded |
| `files.show_extensions` | bool, on | off: Files leaves the last known extension out of file names |
| `files.sort` | 0-5 | sort order of Files: name, size and time of change, each ascending and descending |
| `files.view` | 0-1 | Files shows a folder as a list (0) or as icons (1) |
| `files.icon_size` | 0-2 | size of the icons: small, normal, large |
| `files.pins` | a counter | goes up when the pinned folders of Files change ([ui-guide.md](../ui/ui-guide.md#11-files-and-editor)); not validated by the registry |
| `open.<extension>` | program name | the app that opens files with this extension (`apps/explorer.rs`, the Info window); unset: the usual one |
| `keyapp.autolock_min` | 0-240, default 5 (not validated by the registry; KeyApp clamps) | idle minutes before KeyApp locks the vault, 0 = never; set in KeyApp, options button > Auto-Lock... ([keyapp-design.md](../security/keyapp-design.md)) |
| `keyapp.autolock_min` | 0-240, default 5 (not validated by the registry; KeyApp clamps) | idle minutes before KeyApp locks the vault, 0 = never; set in KeyApp, options button > Auto-lock... ([keyapp-design.md](../security/keyapp-design.md)) |
| `input.method` | id, `en` | active input method ([text-input.md](../ui/text-input.md)); only English exists |
| `mouse.speed`, `mouse.scroll_speed` | 10-400 and 25-400 (percent), default 100 | pointer speed (relative pointers only) and wheel speed ([pointer.md](../ui/pointer.md)) |
| `mouse.acceleration` | bool, default 1 | slow movement is finer, fast movement goes further (relative pointers only) |
| `mouse.double_click_ms` | 200-900, default 450 | time within which two presses are a double click |
| `mouse.natural_scroll`, `mouse.swap_buttons` | bool | reversed wheel direction; right button as the primary one |

Other keys can be created freely by apps (`setting_set_int("myapp.size", 3)`); only the keys above are
validated. A change is saved by the `settingsd` service about 0.3 s after the last write. The service sleeps until
there is something to write: an idle system is not woken for settings.
The file is replaced through `/etc/settings.conf.new` and a rename, so a power cut leaves the old file or the
new one; a temporary file such a cut left behind is deleted when the settings are next loaded. `settings_flush()` writes pending changes at once, waits for a save that is already running and tries a failed
save once more (the kernel log names the error code);
`system_shutdown()` calls it, so a setting changed right before `reboot`, `poweroff`, the power menu or an
update restart is kept ([reliability.md](reliability.md#shutdown-and-restart)).

A key has at most 43 bytes (`SETTINGS_KEY_MAX` in `sdk/include/settings.h` is 44, with the terminating 0), enough
for `notify.mute.` and a full app id of 31 characters. A longer key is refused, never cut: `setting_set_int/str`
return `SETTINGS_E_KEY_LONG`, the system calls `-ENAMETOOLONG`, Rust `settings::try_set_int` and
`try_set_string` `SetError::KeyTooLong`; reading one gives the caller's default. The registry holds 64 entries
and strings of up to 255 bytes; the file buffers are sized for all of them at their longest.

* C: `setting_get_int/str`, `setting_set_int/str`, `settings_version()`, `setting_changed(key)`, `settings_reset()`.
* Rust: `settings::{get_bool, get_int, get_string, set_bool, set_int, set_string, try_set_int, try_set_string,
  version, reset}`. `c3ui` re-reads dark mode and accent when the version changes, so a Rust app
  follows the settings without any code.
* Shell: `settings list | get <key> | set <key> <value> | reset`.

## System Settings app (`prefs`, also in the MeoOS menu)

A sidebar with a search field that narrows the list, and one page beside it (docs/ui/design-system.md, "System
Settings"). Everything applies at once; only setting the clock, the time server and installing an update wait for their button.
`prefs <page>` opens a page: the start of its name is enough.
When the window is lower than they are, the list of pages scrolls under the search field and the page scrolls
on its own, from the sidebar to the window's right edge; each page keeps its own position. A page's buttons
stay at the bottom of the window while there is room, and follow the content when there is not.

| Page | Contents |
|---|---|
| General | computer name (`/etc/hostname`, saved while it is a valid name), reset all settings, restart, shut down (the open apps are asked first, [lifecycle.md](../ui/lifecycle.md)) |
| Appearance | light or dark, accent color (six swatches; the graphite accent can only be set from the shell) |
| Display | the interface size and the screen's resolution (below; [ui-scale.md](../graphics/ui-scale.md)) |
| Keyboard | two views. Typing: key repeat (on, rate, delay, a field to try it), what Caps Lock does, which key is Leader, and with an Apple keyboard what F1-F12 do. Shortcuts: the system's shortcuts by category, most of which can be given other keys, and Restore defaults ([text-input.md](../ui/text-input.md#global-shortcuts)) |
| Battery | only on a machine with a battery or sensors: charge, state, health and cycles, temperatures and fans; read only ([pc-boot.md](../platforms/pc-boot.md#temperatures-and-fans)) |
| Mouse | pointer speed and acceleration (for a mouse, not for a tablet), scroll speed and direction, primary button, double-click time; provisional look ([pointer.md](../ui/pointer.md#the-mouse-page)) |
| Network | one read-only panel per interface: status, addresses, DNS, hardware address |
| Firewall | the switch, the rules and the open ports: see [firewall.md](../network/firewall.md#system-settings); Apply asks an administrator |
| Notifications | Do Not Disturb, a switch per app that has posted (the table scrolls) |
| Date & Time | Set time automatically, time server, date and time (fields while automatic is off), time zone (chosen by city, [below](#choosing-the-time-zone)), 24-hour time; buttons Sync now and Apply ([time.md](time.md#set-time-automatically)) |
| Privacy | which installed app may use what: see [sandbox-design.md](../security/sandbox-design.md); "Background" is the permission for background tasks |
| Services | **Background tasks** of installed apps: state, a switch per task, its last end and its log; **System services**: state and whether each starts at boot ([services.md](services.md#background-tasks-of-apps)) |
| Users | add and remove accounts, change a password, account type, full name, picture, automatic login |
| Storage | how full the system disk is, open it in Files |
| Updates | version and slot, the other system, status, install a `.upd` file of `/var/upd` ([updates.md](updates.md#software-update-page-and-the-interface-for-apps)) |
| About | what the system and the machine are: see [About](#about); copy it as text |

The warning about a
test signing key is printed by `update status` and the boot log, not shown here.

## About

Under the name of the system, five panels of rows. A value that cannot be read has no row, a panel without rows
is not shown, and nothing says "unknown". The values that change (uptime, memory, network, disks) are read again
once a second while the page is shown.

| Panel | Row | From |
|---|---|---|
| System | Version ("0.4.0, amd64") | `/proc/version`, `/proc/cpuinfo` |
| | Build: the date `fs/proc.c` was compiled | `/proc/version` |
| | Started from: the system disk, with ", slot A" or B on a disk with two systems | the disk list, `update_get_info` |
| | Running for ("2 h 14 min") | `/proc/uptime` |
| Computer | Processor; Cores (logical processors, shown as "threads", and the clock where the kernel knows it) | `/proc/cpuinfo` |
| | Memory ("1.2G of 31.7G in use"): what the kernel manages, which can be less than what is fitted | `/proc/meminfo` |
| Graphics | Display: the resolution | `win_screen_size` |
| Disks | one per disk; the system disk with what `/` uses and a bar, a disk with no mounted volume "not in use" | the disk list, `vfs_statfs` |
| Network | Wired (link speed), Address | `net_info` |

"Copy details" stays under the panels and says "Copied" for two seconds. The copied text is a line
`MeoOS: <version>` and one `Name:  value` line for each row except Version (the first line says it) and Address. It holds no address, no name of the
computer or of a user and no serial number.

What the rows say and the copied text are in `prefs/about_rules.rs`, tested on the host by
`tools/test_about.rs` (run by `tools/test-input.sh`); `prefs/about.rs` reads and draws.

**Not shown**, because an app cannot read it: the commit of the build, the computer's model, cores apart from
threads, the graphics processor, the monitor's name and the refresh rate. There is no "Licences" button: the
system has no view of them.

## Display

**Size**: one box for each of 90 % ("More space"), 100 % ("Default"), 125 % ("Larger") and 150 % ("Largest"), with
a sample drawn at the size it really has on the screen (the current size where that one cannot be unpacked). A
click saves `ui.scale` and applies at once. Tab reaches the row, Left and Right change the choice. A size that
would leave less than 800x600 logical pixels is not shown. "Looks like" is the logical size of the screen.

**Screen**: the resolution. The monitor's name and refresh rate have no row: a program cannot read them yet.

## Choosing the time zone

Date & Time shows the chosen city and a "Change..." button. The dialog "Time zone" lists the cities of the
system's zone table ([clock.md](../apps/clock.md)) with their country and the offset in force today, daylight saving
included. Typing filters on city, country and zone name and chooses the first match; Up and Down move; Enter,
a double click or "Change" applies it at once; Esc cancels.

The setting gets the zone's name, so daylight saving follows by itself. A fixed offset left from before is
shown as such ("UTC+7") until a city is chosen. A missing city is added to `tools/tz-cities.txt`. The data is
`rust/c3apps/src/zonepick.rs` (host test `tools/zonepick-test.sh`), the dialog `Ui::picker_dialog`.
