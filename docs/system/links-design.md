# Symbolic links and hard links (design)

**Built:** steps 1 to 4 and 7 of section 8. A link on a disk is reported as one, the system calls and program start
follow it as section 4 says, and the permission check looks at where it leads. Programs make symbolic links with
`symlinkat` (SenFS; littlefs has none), the shell with `ln -s`, apps with meokit's `fs::symlink` and
`Folder::create_link`. Hard links are built (section 6). **Planned:** what section 7 still lists.
**Agreed by the process, sandbox and VFS threads, 2026-12-25.** Facts about
today's code were read at `main` 95bc1c0; where a later state matters (f067b24) it says so. The places
where an agreed rule does not fit the code are listed in section 9.

**Recommendation:** symbolic links now, hard links later. The SenFS library needs no change and no format
change. The work is one resolver, a few system calls and a handful of rules.

## 1. The one rule that carries the design

**The VFS never follows a link. Following is a separate step, `vfs_realpath`, done at the boundary.**
It replaces `vfs_resolve` at every call site that takes a path from a program, a user or a file, and **every
permission check uses its result**.

1. `vfs_realpath(cwd, path, flags)` turns a path into one that contains no link (under `fs_lock`).
2. The permission check looks at that result. It may ask the user, so no lock is held here.
3. The operation (`vfs_open`, `vfs_rename`, ...) is given that result and follows nothing. An open fails on a
   link in any component.

**A component replaced by a link after the check gives an error, never another file.** Today's driver already
behaves so: it walks only through directories (`senfs/src/dir.c:253`) and opens only a regular file
(`fs/senfs_drv.c:501`, which also covers `O_CREAT` on a link); remove and rename act on the name itself. One
operation needs step 1 of section 8: `fsd_setmeta` would change the mode of a link given as the last name. A
race test holds the rule (section 8). So an object is reached only by the names that were checked, and kernel
code that walks folders with `vfs_*` never follows a link without being changed.

This does not stop another thread from **renaming** a directory between 2 and 3. That is as today.

## 2. SenFS

| Question | Today |
|---|---|
| Symlink storage | inode type `0xA` and one item with the target, 1 to 995 bytes (`senfs/docs/senfs-format.md:258,272`, `senfs/include/senfs.h:224`) |
| Calls | `senfs_create` with a target (`senfs/src/dir.c:327`), `senfs_readlink` (`dir.c:310`), `senfs_link` (`dir.c:377`, refuses directories); unlink and rename work on names; rename between two names of one inode does nothing (`dir.c:498`) |
| Missing in the library | nothing |
| Feature flag | none: links are part of format version 1, and the checker and repair know them |
| Who can make one today | programs (`symlinkat`, `linkat`), the shell (`ln`, `ln -s`) and the host tool (`senfs/tool/put.c:77-90`) |

**What this build does with a link or a second name already on a disk** (read, not run). No path was found that
loses data or crashes.

| Operation | Symlink | File with two names |
|---|---|---|
| list, stat | a regular file, size = target length (`fill_info`, `fs/senfs_drv.c:374-385`) | two ordinary files; `nlink` shows 1, `ino` 1 (`proc/syscall.c:374-378`) |
| open, read, copy | fails with EINVAL (`senfs_drv.c:501`); `cp -r` reports or skips it | shared content |
| rename, delete | acts on the link | acts on one name; the other stays |
| `du` | counts the target length | counts the file once per name |
| path through it | ENOTDIR | (directories cannot have two names) |

A build with the littlefs driver cannot read a SenFS disk at all.

## 3. Resolver

Today `vfs_resolve` is textual: it drops `.`, and `..` removes the previous name (`fs/vfs.c:104-137`); paths are
limited to 1023 bytes and names to 255 (`VPATH_MAX` 1024, `VNAME_MAX` 256, `include/vfs.h:8-9`).

`int vfs_realpath(cwd, path, flags, closed, out, res)` (`include/vfs.h`).

**Open and stat: the operation is the lookup.** `openat`, `newfstatat`, `statx` and `faccessat` do not walk a
path first. When it has no `.`, `..` or `/` at its end and is not relative to a folder descriptor, and the
process may use it **as written** without a question to anybody (`perm_path_granted`), the VFS operation is run on
that text (`vfs_plain_path`). It fails on any link: a link as a folder of the path gives ENOTDIR, a link as the
last name ELOOP from an open and a `VT_LINK` from a stat. Then, and also when the text is not granted, the path
is walked as below and the walked path is checked, with a question if one is due.

Why nothing is touched without the check of the real path:

* The operation looks the path up and acts in one hold of the file system's lock. Where it succeeds, every name
  before the last was a folder and the last was no link at that moment. A path of which this is true, with no
  `.`, `..` or empty name, names that object literally: the text is the resolved path, the one that was checked.
* A folder that is swapped for a link between the check and the operation changes nothing in this: the operation
  meets the link and fails. Nothing was opened, created or truncated, because the lookup comes before all three.
  The walk then finds where the link leads and that place is checked.
* A process learns nothing more than before. A text it is not granted goes the old way, where the refusal comes
  before any lookup error. A text it is granted and that meets no link is the real path, so its errors speak of a
  place the process may look at.
* The check before the operation is for the access that the operation uses: an open that may create, truncate or
  append is checked for writing, not only for reading.
* The quick way never asks the user: a question must name where the path really leads, which is not yet known.

The open of a folder takes two VFS calls (stat, then opendir). Each refuses a link by itself.

**One lookup for a path without links.** A driver walks through directories only. So when it finds an entry
under the path as text, and that entry is no link, no name on the way was one: the path is the answer
(`rp_plain`, `fs/realpath.h`). This is not done for a path with `.` or `..`, which mean something else behind a
link. Everything else (a link, a missing name, an error) takes the walk described below. The one-lookup answer
asks no search permission: the operation that follows does.

- Flags: `VFS_FOLLOW_LAST`, `VFS_MISSING_LAST_OK` (create), `VFS_WANT_DIR` (set when the path ends in `/`).
- The working directory is taken as it is: a name in it that has become a link gives ENOTDIR, it is not followed.
- It takes the **raw** path. Name by name: `.` is skipped; `..` removes the last name of the **resolved** part,
  so it means the real parent; a link replaces itself with its target (absolute: start again at `/`; relative:
  from the directory that holds the link).
- At most 40 links: ELOOP. A result or a pending remainder that does not fit: ENAMETOOLONG.
- Search permission is checked on every directory walked, as `walk` does now (`vfs.c:77-91`).
- Under `/proc`, `/dev` and `/bin` (`vfs.c:140-147`) there are no links: the rest is appended as text. A link
  may point there; the check then sees `/dev/...`. There is only one disk volume, so nothing else to cross.
- A dangling link: with `FOLLOW_LAST|MISSING_LAST_OK` the result is the target (creating through a link creates
  the target); without it, ENOENT.
- In a sticky directory that others may write (`/tmp`), a link is followed only if the follower or the
  directory's owner owns it (Linux `protected_symlinks`).
- **A refusal comes before ENOENT.** When resolving fails, `out` holds the resolved part followed by the rest of
  the path (`.` and `..` taken textually). The caller runs the permission check on that first and only then
  reports the error. Otherwise ENOENT against EACCES tells an app what exists in folders it may not see.
- **A link inside an always-closed place is not followed for a sandboxed app; the call is refused.** The caller
  passes a predicate that the resolver asks, with the link's own path, before it reads the link. It must not
  prompt. It fits the code: the `SBX_PATH_NEVER` answers of `sbx_core_path` are decided before any grant is
  read (`sdk/kernel/sandbox_core.c:583-617`), so they can be split into a pure function that takes no sandbox lock
  under `fs_lock`. "Closed" means closed for reading.
- **No path buffer on the stack, and no length written as a number.** The work buffers come from the heap and
  take their sizes from `VPATH_MAX`, so the resolver works unchanged with 256 or 1024. A target that does not
  fit a path buffer is refused (ENAMETOOLONG), so no buffer of the longest stored target is needed.

**Cost.** The walk asks the driver about each name and about the folder it is in, and the driver looks every
path up from the root: the number of lookups grows with the square of the depth. Measured on arm64 under HVF
(`linktest bench`, microseconds per call, no link in the path, file cached):

| Path | `stat` before | walk only | with the one lookup | `open` and `close` before | with the one lookup |
|---|---|---|---|---|---|
| 3 names | 0.85 | 2.3 to 3.2 | 1.3 | 2.8 to 4.5 | 3.1 |
| 8 names | 1.4 to 1.5 | 9.5 to 10.7 | 2.4 to 2.8 | 4.2 to 4.9 | 5.2 to 6.3 |

These figures are of step 4, before open and stat left the lookup to the operation (above). Measured again
since: `stat` 0.67 to 0.68 at 3 names and 1.4 to 1.8 at 8, `open` and `close` 2.4 to 2.5 and 4.0 to 4.6: the
figures of before step 4. A path **with** a link pays the whole walk. A driver call that looks up one name under an inode would make the
walk linear, and one call that resolves and stats at once would take the extra lookup away (**Planned**).

The driver gains `fsd_readlink` and `fsd_symlink` (the littlefs driver answers that nothing is a link);
`struct fsd_info` (`fs/fsdrv.h:11-16`) gains a link type and the inode number. `fsd_setmeta` refuses a link
(ELOOP): its mode and owner are fixed (`0777`, the creator).

**Path limits are not a condition for links.** They stay with the VFS thread. Its figures: raising them touches
159 lines that use `VPATH_MAX` in 42 files and about 113 stack buffers. Its cheap first step is `VPATH_MAX`
256 with names staying at 63, so the directory entry layout does not change; stack depth is not measured.
**Separate later step:** find what npm and Go really need, by taking the longest path and the longest name that
`npm install` and `go build` make for real projects. Neither has been measured. 256 may not be enough, and a
name limit above 63 does change the entry layout.

## 4. System calls

arm64 numbers; flag values per architecture as in `proc/syscall.c:97`. "Follows" is about the last name; links
earlier in the path are followed unless the row says otherwise. Every call goes through `user_path_at`
(`proc/syscall.c:74-88`), which therefore gets a follow argument per caller.

| Call | No. | Follows | Notes |
|---|---|---|---|
| `openat` | 56 | yes | `O_NOFOLLOW` (arm64 `0100000`): ELOOP on a link, ENOTDIR with `O_DIRECTORY`. `O_CREAT|O_EXCL`: no, EEXIST |
| `newfstatat`, `statx` | 79, 291 | yes | `AT_SYMLINK_NOFOLLOW` (0x100): no |
| `faccessat` | 48 | yes | |
| `readlinkat` | 78 | no | EINVAL for what is no link; `/proc/self/exe` answers the program's path |
| `symlinkat` | 36 | no | the target text is stored as given (1 to 995 bytes; empty: ENOENT); write permission where the name is made. x86-64's `symlink` 88 too |
| `linkat` | 37 | no (`AT_SYMLINK_FOLLOW`: yes) | hard links: section 6 |
| `unlinkat` | 35 | no | honours `AT_REMOVEDIR` (0x200). A last name `.` or `..` is refused (EINVAL), here, in `renameat` and in `C3_trash`: behind a link it would be the target or its parent |
| `renameat`, `renameat2` | 38, 276 | no | `RENAME_NOREPLACE`: a link counts as existing |
| `fchmodat` | 53 | yes | |
| `fchownat` | 54 | yes | `AT_SYMLINK_NOFOLLOW`: the owner of the link itself changes, as with `lchown`. An id of -1 is kept; others outside 0 to 65534: EINVAL (`fchown` too). Root changes the user; the owner may only set the group to their own or keep the one there is |
| `mknodat` | 33 | no | a link there: EEXIST |
| `mkdirat` | 34 | no | a link there: EEXIST |
| `chdir` | 49 | yes | `cwd` holds the resolved path |
| `statfs`, `inotify_add_watch` | 43, 27 | yes | |
| `C3_realpath` | 0x105D | yes | the resolved path of an existing file, after the check of an open for reading, or for writing with `C3_REALPATH_WRITE` |
| `C3_spawn`, `execve` and the `PT_INTERP` path | | yes | identity and "installed code" come from the **resolved** path; the spawn `cwd` too |
| `C3_launch` | | **not yet** | takes a command line; the word is looked up as written, so a link is not a program (**Planned**) |
| `C3_trash` | | no | trashes the link |
| `C3_update` apply, package install | | **refused** | the path of the file is taken without following; a link in any component fails (section 5) |

`utimensat` and `truncate` by path do not exist.

**A trailing slash.** It follows the last link, also for calls that otherwise would not (`lstat("dir-link/")`
gives the folder). The calls that remove or move a name (`unlinkat`, `renameat`, `C3_trash`) never follow:
there `x/` names `x`, which must be a folder (ENOTDIR for a link). `mkdirat` of a name that is a link gives
EEXIST.

**Where it happens.** `proc_realpath()` and `user_path()` (`proc/syscall.c`) are the boundary. What the kernel
does with a path afterwards is textual and follows nothing, so a link put there after the check gives an error.
The same holds for everything that starts a program without a system call: services, login items and the shell
take a path as written (a program file that is a link is not started).

**Types:** `VT_LINK = 4` in `struct vstat` and `vdirent` (`include/vfs.h:10`), `DT_LNK` (10) in `getdents64`
(`syscall.c:421-444`), `S_IFLNK` and real `st_ino` in `stat`. `vstat` has four bytes of tail padding for a
32-bit inode number, so the sizes (`include/vfs.h:31`, shared with `meokit`) do not change. Programs need
`st_ino` to see that two paths are one file (`cp`, `du`, Go's `SameFile`).

**The user library keeps "never follows":** programs reach the file system through `sdk/user/lib/fs.c`, so
`vfs_stat` there passes `AT_SYMLINK_NOFOLLOW` and `vfs_opendir` passes `O_NOFOLLOW`, and a new
`vfs_stat_follow` serves callers that want the target. Walkers that list and stat never enter a link without
edits. `vfs_open` follows, as on Linux, so code that writes needs section 7.

**`openat2` (437) and names relative to a folder descriptor** (step 5; written, not yet built or run). `struct open_how`
`{ flags, mode, resolve }`; a longer one must be zeros behind the three (E2BIG), a shorter one is EINVAL, as are
unknown flags, unknown `resolve` bits and a mode without `O_CREAT`. With `resolve` 0 it is `openat`.

| `resolve` | A link that would be followed | `..` or a path from the root |
|---|---|---|
| `RESOLVE_NO_SYMLINKS` (0x04) | ELOOP, anywhere in the path | as usual, `..` means the real parent |
| `RESOLVE_BENEATH` (0x08) | EXDEV | EXDEV |
| both | ELOOP | EXDEV |

Differences from Linux, both deliberate: `BENEATH` refuses every `..`, also one that would stay below the folder;
and `BENEATH` alone follows no link at all, where Linux follows those that stay below. Neither falls back to the
walk that follows links. The permission check is the one of every other call: no flag skips it. Restriction
levels refuse the call; a helper without the files right is checked as for `openat`.

The calls relative to a folder descriptor otherwise follow links as Linux does. **One name** below a descriptor
needs no walk and no memory. It goes by the folder's path, which the VFS keeps up to date through renames and
which holds no link, **not by its inode**: no driver call takes the descriptor's handle.
The path is taken, checked, and taken again under the lock that holds off renames, so the call goes to the folder
that was checked. The rules for the descriptor:

* The folder was removed: every name in it gives ENOENT.
* The folder was moved, also into a place that is closed to the process: the permission check uses the folder's
  path **at the time of the call**, never the one it was opened under, and the call is made only if the path is
  still that one when it runs.

## 5. Sandbox and permission checks

A link that lies under `/etc` (other than `timezone` and `hostname`) is in a closed place: following it gives a
sandboxed app EACCES, although reading what it leads to might be allowed. This is stricter on purpose.

**Every check receives the result of `vfs_realpath` and looks at that path only.** The one other check is the
closed-place question about a link's own location (section 3). With that, the path rules
(`sdk/kernel/sandbox_core.c:581-637`) need no change, and the statement that there are no links
(`docs/security/sandbox-design.md:281-282`, `proc/syscall.c:84-85`) is replaced by section 1.

| Concern | Rule |
|---|---|
| Sandboxed apps and `symlinkat` | allowed: a link gives nothing, access is judged at the target |
| `linkat` | refused for everyone for now |
| An app links from its data folder to somewhere outside | judged at the target |
| `O_CREAT` through a dangling link | the check receives the target, so the target's parent decides |
| A prompt | names the resolved target. A closed place is refused without a prompt |
| A missing name | the refusal comes before ENOENT (section 3) |
| `readlink`, `lstat` | checked at the link's own location. They may show a target outside, as text, never content |
| The file chooser | applies its closed-places check to the resolved target of what was picked |
| Delete, rename, recursive copy, trash | act on the link itself, never on its target |
| Save | a safe save resolves the path first, writes its temporary file next to the real target and renames over that, so the link stays and its target gets the new content; the permission check looks at the resolved path |
| Archive extraction | never goes through a link. The destination is opened with `RESOLVE_NO_SYMLINKS`; every folder and file below it is created relative to a directory descriptor, never by full path again (section 4). A remaining race is not acceptable: an app that can write to the destination could send a system extractor to a place the app cannot reach |
| Service definitions, `~/.login-items` | read without following (`kernel/init.c:442-487`, `gui/session.c:394`); the programs they name are started without following |
| `sshd` | refuses to use `~/.ssh` or `authorized_keys` when either is a link, and logs why |
| Device and `/dev` routing by string (`syscall.c:163-168`) | runs on the resolved path |
| Program identity (`proc/exec.c:122-155`), helper file rule (`proc/helper.c:52-57`) | resolved path |
| `httpd` prefix test (`net/httpd.c:221-231`) | resolve first, then test |
| Home directories from `/etc/passwd` used by rules | resolve when loaded |

**Work that runs as root refuses a link in any component.** It uses `vfs_*` without `vfs_realpath`, so this
holds by construction; each needs a test, because a later change to follow would let a user delete or take
over any file.

| Work | Where |
|---|---|
| App data creation and removal | `kernel/sandbox.c:408, 1057-1157` |
| Package install and upgrade, and removal. Packages hold only files today (`sdk/include/pkg.h:74-77`), so link entries cannot occur; a format that gains them must refuse them | `kernel/pkg.c` |
| Account creation and removal, ownership walks: a link met in a walk is skipped, not followed | `kernel/users.c:508-531` |
| Writes to the settings and grant databases | `kernel/users.c:80-100`, `kernel/sandbox.c` |
| Logs | `kernel/svc_log.c:46-150` |
| Trashing from the kernel, the key vault | `fs/trash.c:35-45`, `lib/keyapp_sys.c:178-213` |
| Updates | `kernel/update.c` |

Screenshot and recording files and the emptying of the trash were agreed in the same list, but they are not
work of the kernel or of root in this code (section 9).

## 6. Hard links

**Built 26/12**, for WebKit's disk cache: each cached record keeps its body under a second name and WebKit
throws away a body whose link count is 1. Without links nothing is cached.

- `linkat` (37, amd64 265) makes a second name for a **regular file**: no folder, no symbolic link
  (`AT_SYMLINK_FOLLOW` is accepted and changes nothing). **Its owner or root** (`EPERM` otherwise), the folder of
  the new name writable, one volume (`EXDEV`), the name free (`EEXIST`). `vfs_link` in `fs/vfs.c`, `fsd_link`
  in the drivers (SenFS: `senfs_link`; littlefs: `EPERM`).
- **A program in the sandbox, installed or run by its path, links only inside its own data folder**
  (`<home>/.appdata/<id>`, both names; `EPERM` otherwise, `sys_linkat` in `proc/syscall.c`), and renames cannot
  take such a pair apart across the folder's edge (`rename_by`). A path rule cannot see a second name, so a file
  with one name inside and one outside would stay the program's after its permission is gone. The rules:
  [sandbox-design.md](../security/sandbox-design.md#second-names-of-a-file). A system program or a user's own shell links
  and renames as on Linux.
- `stat`, `statx` and `fstat` report the number of names (`nlink`); a folder says 1, as a program that counts
  subfolders reads "unknown". `struct vstat` has `nlink` in what was padding (size unchanged).
- The open-file handling was already correct (`fs/senfs_drv.c`): a file keeps its data while one name or one
  open descriptor is left.
- **Not done:** "Delete for good" in the trash removes one name only, so a file linked elsewhere keeps its data;
  the trash says nothing about it. `link` (amd64 86) is not there: programs use `linkat`.

## 7. Programs

Recursive walkers never follow. Listing and `vfs_stat` do not follow by themselves; the work is to treat a link
as a link, and to keep writers from going through one.

**What `..` means behind a link.** A program takes the real parent, as on Linux: the system calls resolve the
path as written (`vfs_realpath`), and the shell's commands do the same (`shell/path.c`), so `find link/..` and
`rm -r link/..` see one tree. An interactive `cd` alone works on the text: it drops `..` first and then enters
the real folder of what is left.

| Program | With a link |
|---|---|
| Shell commands, redirections, patterns, completion, `vi` | follow, as a program does; `rm`, `rmdir`, `mv` and `ls -l` act on the link, and `rm link/`, which would mean the folder behind it, is refused |
| `ls -l`, `stat`, `test -L` | show the link and where it leads; `ls`, `test -e -f -d -s` and `cd` follow |
| `chmod`, `chown` | a named link is followed, one met in a tree is left alone |
| Save (`meokit::fs::Replacement`) | writes the file the link leads to and keeps the link; a link that leads nowhere is an error |
| `cp -r`, `meokit` copy jobs, Files copy | a link is left out and named in a message (there is no call yet that could copy it); a link at the destination is replaced, not written through |
| Same-file and into-itself tests of copy and move | compare resolved paths; a copy of one file compares file numbers, and resolved paths where the file system has none (littlefs) |
| Deleting a tree, the Trash, the archive extractor | hold each folder open, so a folder swapped for a link cannot redirect them |
| `find`, `grep -r`, `sed -i`, `gzip` | `find` tells links from files and `-delete` stays below the start; `grep -r` does not read through links; `sed -i` and `gzip` refuse one |
| `tar`, `zip` | report a link and store no part of what it leads to; a link that is the archive being read is followed |
| Files | shows a link to a folder as a folder, so it opens; deleting, renaming and moving act on the link; Info offers no change of access on one |
| `senfs` host tool | `extract` writes through no link that is already in the host folder; `put -r` does not follow one that appeared after it looked |

**Moving a relative link.** A move takes the link as it is, text and all. A relative one is read from the folder
it is then in, so it can lead somewhere else afterwards, or nowhere, or to itself (a link naming `f` moved to
where it is called `f`).

**Done** with step 7:

| Program | Change |
|---|---|
| `ln`, `ln -s` | the shell's: a hard link, or a symbolic one with the text as given |
| `realpath`, `readlink` | resolve links through the system; `readlink` alone prints a link's text |
| `patch` | replaces the file a link leads to, from a new private temporary file |
| Desktop icon positions, shortcuts, wallpaper copy | positions saved with `fs::save`; a new shortcut, the wallpaper copy and its guard made with `create_new` |
| Photos, Video, Settings | saved with `fs::save`: a new temporary file, never one through a link |
| Software downloads and package repository files | a download through a link goes to its file, as a save does; a `.part` that is a link is removed, never continued |
| File chooser | already safe: a save goes to a new file beside the name, and a link folder or a name that is no plain file is refused |

**Planned:** the Desktop and Info show a link to a folder as a file; Files' copy changes (section 7, "left from
the review").

**The chooser and sandboxed apps (read at f067b24).** No sandboxed app can get a path from the chooser. It
answers on its standard output, so the asker must start it with a pipe. A program that is not a system app may
spawn only its own helpers (`proc/spawn.c:224, 256`), and putting a window over the asker's is refused to it
(`proc/spawn.c:225-226`). `C3_launch` (`proc/sys_c3.c:42-50`) gives the starter no pipe, and a chooser without
an asking window answers "cancelled" (`rust/c3apps/src/apps/filechooser.rs:6-10`). `meokit::chooser` says the
same (`sdk/rust/meokit/src/chooser.rs:2-3`). The check is needed when the chooser is opened to sandboxed apps.

## 8. Order of work

Each step merges alone. Sizes are estimates in lines, tests included. This work writes the system call part
and the processes thread reviews it. **Changes to the open and start paths in `proc/` are merged only after
that thread's file `mmap` and `execve` steps.**

| # | Step | Owner | Lines | Waits for `mmap`, `execve` |
|---|---|---|---|---|
| 0 | `unlinkat` honours `AT_REMOVEDIR` (a bug today, without links) | processes | 40 | no |
| 1 | Tell the truth about what is on disk: link type, inode number, `d_type`, `stat`; open and chmod on a link fail with ELOOP; `fsd_setmeta` refuses a link; user library passes the no-follow flags | VFS, processes | 150 | no: it changes `stat` and `getdents`, not the open or start paths |
| 2 | `fsd_readlink`, `vfs_realpath` with the closed-place predicate and partial result, unit tests; nothing calls it yet | VFS | 250 | **no** |
| 3 | Root work: the tests of section 5 over planted links, the few fixes they find | VFS, sandbox | 220 | **no** |
| 4 | **Done**, but for `C3_launch`. System calls, `chdir`, spawn, exec, `PT_INTERP`, `httpd`, `sshd` use `vfs_realpath` and check its result; `readlinkat`, `O_NOFOLLOW`; a small call that returns the resolved path; race test. `vfs_code_path()` must be asked about the resolved path (a link below `/data/apps` or `/lib` would otherwise lend its place to a file elsewhere). `inotify_add_watch` follows. Ends two gaps of today: `faccessat` answers 0 for a dangling link (Linux: ENOENT), and `vfs_resolve` drops `..` as text, so `a/link/..` gives `a` | this work, processes reviews | 330 | **yes** |
| 5 | **Written, not yet run.** `openat2` with `RESOLVE_NO_SYMLINKS` and `RESOLVE_BENEATH`, and names below a directory descriptor (section 4) | this work, processes reviews | 330 | **yes** |
| 6 | Sandbox rules of section 5 with their tests, sandbox design document updated | sandbox | 250 | after 4 |
| 7 | **Done.** `symlinkat`, `fsd_symlink`, `ln -s`, meokit's `symlink` and `Folder::create_link`: the step that lets the system create links (see below) | this work | 120 | after 4 and 6 |
| 8 | **Written for what section 7 lists as done.** Programs of section 7 | shell and apps | 420 | after 5 and 7 |

**Link creation was switched on last**, after the sandbox rules of step 6 (sandbox-links-fix), the meokit
wrappers (`followed_metadata`, the metadata of an open file, `read_link`, `canonicalize`) and the programs of
section 7 that wrote through a link.

The SenFS library has nothing to do for symlinks. Before the process work is merged, steps 0, 2 and 3 can
start.

**Tests.**

| Area | Tests |
|---|---|
| Resolver | relative and absolute targets; `..` after a link; 40 and 41 links; too long; dangling; trailing slash; into `/dev` and `/proc`; sticky `/tmp`; search permission; the same suite built with a larger `VPATH_MAX` |
| Race | one thread swaps a name between a directory and a link to a forbidden folder while another opens a file below it, and one swaps the last name, for some thousands of rounds: every open gives the checked file or an error |
| Step 4 gaps | `faccessat` on a dangling link gives ENOENT; `a/link/..` through a system call is the parent of the link's target |
| Following calls | program start, `execve`, `PT_INTERP` and `chdir` through a link act on the target |
| Sandbox | an app creates a link; `linkat` is refused for a system program too; a link out of the data folder, through a parent, and on create through a dangling link; a missing name behind a forbidden folder gives EACCES, not ENOENT; a link in a closed place is refused; a prompt shows the target and a closed place gives none; `readlink` and `lstat` show an outside target and reading through it is refused |
| Chooser | picking a link to a closed place is refused |
| Acting on the link | delete, rename, recursive copy (into a link, over a link) and trash leave the target unchanged; a save through a link changes the target and keeps the link |
| Extraction | an archive unpacked over a tree with planted links, while another thread swaps folders for links, writes nothing outside; `openat2` with `RESOLVE_BENEATH` refuses a link and `..` |
| Services, login items | a linked service definition, `.login-items` or program is not used |
| `sshd` | a linked `~/.ssh` and a linked `authorized_keys` give no login |
| Root work, one each | app data creation and removal; package install, upgrade and removal (and a package with a non-file entry is refused); account creation, removal and ownership walk; settings and grant database writes; log writes; update apply; trashing: a planted link leaves its target untouched |
| Programs | screenshot and recording saved into a linked folder fail; emptying a trash that holds a link removes the link only |

## 9. Where the agreed rules do not fit the code

| Rule | What the code says | Proposal |
|---|---|---|
| Root refuses links for screenshot and recording output | these files are written by programs of the user, not by root | the same `openat2` flag. Agreed |
| Root refuses links for trash emptying | emptying is done by the Trash app as the user (`rust/c3apps/src/trash/mod.rs:336-360`); it lists without following and removes names | keep the walker as it is and test it. Agreed |
| "Services don't follow links" | settled with the sandbox thread: a service's program file may not be a link either | section 5 says so |
| The file chooser applies its closed-places check | the chooser at f067b24 hides dot names and has no closed-places check of its own | the sandbox thread adds it |
