# App permissions

What an app made with the [SDK](sdk.md) may be allowed to do. The app lists the keys under `permissions` in
[package.conf](package-conf.md); the user decides. How the system enforces it: [sandbox-design.md](../security/sandbox-design.md).

## The keys

| Key | Lets the app |
|---|---|
| `documents`, `downloads`, `desktop` | read and change files in that folder of the user's home |
| `disk` | read and change every file the file permissions allow |
| `network` | connect to the network (outgoing connections) |
| `clipboard` | read the clipboard (the focused app may always write to it) |
| `launch` | start other apps |
| `settings` | change system settings |
| `background` | keep background tasks running while its windows are closed |
| `windows` | see which windows are open, their apps and where they are; no titles and no content ([gui.md](../graphics/gui.md), "The list of open windows") |
| `window-thumbnails` | see small pictures of those windows; needs `windows` too |
| `gpu` | use the graphics processor for 3D work, and read the list of graphics drivers in `/usr/share/vulkan/icd.d` (not asked at first use: declaring it is enough until the user says no) |
| `contacts` | read the user's contacts, one vCard file per person; "All files" does not include them ([handoff.md](../apps/handoff.md#contacts-permission)) |
| `notifications`, `camera`, `microphone`, `keychain-others` | defined by the system; see [sandbox-design.md](../security/sandbox-design.md) for what is enforced today |

## How they are enforced

The build stores the list inside the program (the manifest note; its format and the id rule are defined in
[syscall-design.md](../kernel/syscall-design.md), "Programs"). **The sandbox enforces it**
([sandbox-design.md](../security/sandbox-design.md)): an app made with the SDK is denied everything by default; a permission
works only if the manifest lists it *and* the user allowed it, and the user is asked in a system prompt the
first time the app uses it. Always allowed: the app's own data folder, its own windows, its own processes, time,
memory. What is running besides them an app is not told
([sandbox-design.md](../security/sandbox-design.md#what-an-app-sees-of-other-processes)); no permission changes that. An
empty `permissions =` line, or none, is valid and means "nothing": enough for an app that only uses its own data
folder.

## Alarms and time zones

Alarms and time zones (`alarm`, `tz` in [sdk-api.md](sdk-api.md)) need no permission to use. An alarm arrives
as a notification, though, so an app that sets alarms must declare `notifications`: without that permission the
alarm is set and fires, but shows nothing ([alarms.md, "Permission"](../system/alarms.md#permission)). The
system's time zone table (`tz::system_table`) is open to every app, read only.

## First-party and third-party apps

Apps signed by MeoOS are first-party; every app made with this SDK is
third-party. The system tells them apart by the signature, never by what an app says about itself. Three
permissions exist only for first-party apps: `screen` (capture the screen), `input` (control pointer and
keyboard) and `dev-install` (install development
builds). `net-listen` (accept incoming network connections) is open to every app that declares it, but a
third-party app can be reached from the local network only
([sdk-api.md, "Incoming connections"](sdk-api.md#incoming-connections)). A third-party app that declares one of
the three is refused at install and never gets it at run time, so
`meoapp build`, `run` and `package` refuse such a manifest (`bad-manifest`, exit code 2). The rules are in
[sandbox-design.md](../security/sandbox-design.md), "App origin and restricted permissions".

## Identity at run time

`meoapp run` puts the program at `/data/apps/<id>/app.elf`, so it runs as the
installed app `<id>` (`meoapp status` shows it in the `app_id` column), third-party and sandboxed. A program
started by its path instead gets an identity the loader makes up (`file-<hash>`) and has no data folder.
