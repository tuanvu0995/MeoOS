# Plan: pick one file, paste once, helpers with fewer rights

**Built: paste by the user's own action** (part 1, [sandbox-design.md](sandbox-design.md#paste-by-the-users-own-action)) **and opening and
saving a file** (parts 3 and 4, [sandbox-design.md](sandbox-design.md#a-file-the-user-picks)). The rest is planned or partly built (the table
below). It extends [sandbox-design.md](sandbox-design.md). Line numbers are
those of the tree this page was added to.

An installed app cannot use the system's Open and Save window. To attach or save one file it asks for all of
Downloads or Documents, and to paste it needs the whole `clipboard` permission.

## What exists

| Mechanism | What it gives | Where |
|---|---|---|
| File chooser | a **path**, to system apps only (they may start programs). `Choice` is already a handle, so that an open file can be added without changing the callers | `sdk/rust/meokit/src/chooser.rs:38`, `rust/c3apps/src/apps/filechooser.rs` |
| Drag and drop | a sandboxed target gets one read-only descriptor per dropped file, after a real drop | `proc/dnd_grant.c:45`, `gui/dnd.c:437` |
| Hand-off | a descriptor the sender already holds goes to another app; needs one real click or key press | `gui/compositor.c:1753`, `proc/sys_handoff.c:21` |
| Show in Files | the same press rule, for a descriptor | `gui/compositor.c:1739` |
| Clipboard | read by the focused window **and** with `clipboard`, or after the user's own paste | `proc/sys_c3.c`, `gui/compositor.c` |
| Real input | the display server records each key press or click that was not injected | `gui/compositor.c:5702` (menu), `:7042` (key) |
| Rights mask | a helper without files, network, windows or spawning ([helpers.md](../packages/helpers.md)) | `proc/spawn.c:296` |
| GPU | `gpu` is checked when `/dev/gpu0` is opened, for programs that are not the system | `proc/syscall.c:455`, `proc/gpu.c:703` |

## 1. Paste by the user's own action

Built: [sandbox-design.md, "Paste by the user's own action"](sandbox-design.md#paste-by-the-users-own-action).
Still open: the text field's right-click "Paste", which the app draws itself. The system cannot tell a choice in it
from any other click in the window, so it asks for the permission until the display server draws that menu.

## 2. A file dialog that hands over only the chosen file

Opening is built; what it does is in [sandbox-design.md](sandbox-design.md#a-file-the-user-picks), and where that
differs from the sketch below (the chooser answers with a descriptor, not a path) that page is right. Saving is
planned.

```mermaid
sequenceDiagram
    participant A as App
    participant D as Display server (broker)
    participant C as filechooser (system, trusted window)
    A->>D: pick(window, open or save, filter, name)
    D->>D: one real press, unused?
    D->>C: start from the system image, over the window
    C->>D: chosen path (only this program may say so)
    D-->>A: window event
    A->>D: take
    D-->>A: descriptor and base name, never a path
```

* **Broker.** Like hand-off: the display server holds one pending answer per app and dialog, and the kernel
  starts the chooser by its full path, as it starts `permd`. The app cannot start, draw into or click it. It
  shows the asking app's name and id.
* **Trusted window.** Required first ([ui-guide.md](../ui/ui-guide.md#the-file-chooser-open-and-save-as)): today
  injected input can drive the chooser and another app can cover it.
* **Open.** The checks of a drop: a regular file, the file system's own name for it, the same file number after
  opening, not in the closed places (`perm_drop_closed()`). The descriptor is read-only and closes on exec.
* **Save.** Proposed: the kernel makes a temporary file beside the target and hands out a writable descriptor;
  a **commit** call renames it over the target. A crash leaves the old file whole. The simple form (truncate the
  target and hand it over) loses data on a crash.
* **What the app may not choose:** the start folder. The suggested name has no `/` or control characters;
  filter texts are bounded and checked. The user confirms a replacement in the chooser.
* **Grant.** The descriptor itself: it lasts as long as it is open and may be passed to the app's helpers.
  "Open recent" for sandboxed apps would need stored grants and is not part of this plan.
* **API.** `chooser::Choice` gets `file()`; `path()` stays for system apps. A C call for programs without the
  toolkit (a browser). Helpers, masked and restricted processes are refused. One file at a time.

**Risks.** A confused deputy: the chooser is unrestricted and its answer becomes a right, so only the process
the kernel started for this request may answer it. Writable descriptors to user files are new; `linkat`,
`fchmod` and `/proc/self/maps` must be audited against them.

**Size:** open medium (500 to 700 lines), save medium (300 to 400 more).

## 3. Helpers with fewer rights

The first case, the GPU (a web process that must not reach `/dev/gpu0`), is built as a call of its own:
[gpu-device.md, "Giving up the GPU"](../graphics/gpu-device.md#giving-up-the-gpu). Unlike the first proposal, mapping a buffer
descriptor received later is refused.

**Still planned:** a `C3_spawn` flag that does it for the child (outside `C3_SPAWN_MASK`), the same rule for the
Vulkan driver's folder, and a mask of permissions when a second case appears.

## Order and owners

| Step | Work | Size | Owners |
|---|---|---|---|
| 1, built | paste grant, "is there text", paste role in menus | small | compositor/window (grant), clipboard (calls), sandbox (rule), toolkit (menus) |
| 2, built but for the spawn flag and the Vulkan rule | drop the GPU | small | process/kernel (field, inheritance, spawn flag), sandbox (check, Vulkan rule); GPU reviews the `-EBUSY` test |
| 3 | pick a file to open (**built**) | medium | compositor/window (broker, trusted chooser), sandbox (checks), process/kernel (calls, descriptor), files (chooser), toolkit (API) |
| 4 | pick a file to save (**built**) | medium | files and process/kernel (temporary file, commit), sandbox (audit) |

Steps 1 and 2 do not depend on each other or on 3. Step 4 needs step 3. Each step updates
[sandbox-design.md](sandbox-design.md) and adds a QEMU case that also tries the refusals.

## Open choices

| Choice | Proposal |
|---|---|
| Paste after the user chose "Deny" for `clipboard` | still works: "Deny" means no reading on the app's own initiative |
| Right-click "Paste" | later: the display server draws the text menu |
| Save | temporary file and commit |
| Broker of the dialog | the display server, as for hand-off |
| `dropped` | one GPU bit now; a mask of permissions when a second case appears |
| A helper receiving GPU buffers | allow (delegation) |
