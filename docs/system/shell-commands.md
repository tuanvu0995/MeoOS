# Shell commands

Every command the MeoOS shell offers on ARM64, with its options, plus the performance of the data
commands and the known gaps. The language itself (pipes, redirection, variables, loops, limits,
differences from a Unix shell) is described in [shell.md](shell.md).

All commands are written for MeoOS (no BusyBox or other third-party code). They live in:

| File | Contents |
|---|---|
| `shell/cmdio.c`, `shell/cmdio.h` | what every command shares: option parsing, error messages, block input with line splitting, buffered output |
| `shell/path.c` | the paths of commands: symbolic links are followed as for a program |
| `shell/cmd_fs.c` | file commands |
| `shell/cmd_text.c` | text tools |
| `shell/cmd_sys.c`, `shell/cmd_time.c`, `shell/cmd_user.c` | system, clock and user commands |
| `shell/cmd_script.c` | `test`, `[`, `true`, `false` |
| `shell/cmd_unix.c` | `du` (an app) |
| `shell/sh_interp.c`, `shell/sh_pipe.c` | the language and its builtins |

`help` prints the list on the system itself. A command called with a wrong option or without a required
argument prints `usage: name ...` and returns status 2.

## Conventions

- **Input.** A text tool reads the files named on its command line; with no file (or `-` where noted) it
  reads its input: the pipe before it, or `< file`. With neither it reports
  `no input: name a file, or use a pipe or '< file'` instead of waiting on the terminal (`cat` is the
  exception: it copies what is typed until Ctrl-D).
- **Errors** go to the error stream, so they do not enter a pipeline: `cat missing | wc -l` shows the
  message on the terminal and `wc` prints 0. Send them elsewhere with `2> file`, `2>> file` or `2>&1`.
- **Exit status.** 0 success, 1 failure, 2 usage error or (for `grep`, `sort`) a file that cannot be read,
  127 command not found, 130 stopped with Ctrl-C. Output that could not be written to a file (redirection,
  `cp`, `tee`, `wget -O`) gives a status other than 0.
- **Ctrl-C** stops every command, also in the middle of a large file.
- **Binary data.** Lines may contain any byte except NUL. A line longer than one I/O block (32 KB) is
  processed in pieces by the line tools.
- **Limits are errors.** Where a command or the shell has a fixed limit (words on a line, length of a line
  read by `read`, wildcard levels, the reach of `tail`, the depth of `find`), going past it prints a message
  and gives a status other than 0. Nothing is cut silently. The limits are listed in [shell.md](shell.md).
- **Options** can be combined (`-rn`) and an option value may be attached (`-n5`) or separate (`-n 5`).

## Files

A path means to a command what it means to a program: symbolic links are followed, and `..` behind a link is the
parent of the folder it leads to (`cd` is the exception). `rm`, `rmdir`, `mv` and `ls -l` act on the last name
itself. `test -L` (or `-h`) asks whether a name is a link; `-e`, `-f`, `-d` and `-s` ask about what it leads to.

| Command | Description |
|---|---|
| `pwd` | print the working directory |
| `cd [dir]` | change directory; without `dir`, the home directory. `..` is taken from the text, so `cd link/..` comes back to where one was; the directory is then the real one, without links |
| `ls [-la] [path...]` | list directories or files, names in byte order (`.` and `..` first). `-l` long format (mode, owner, group, size; a symbolic link with where it leads, and it is not followed even when named), `-a` also names starting with a dot, plus `.` and `..`. On a terminal names are side by side and colored; into a pipe or a file one name per line. |
| `cat [file...]` | print files; `-` or no file: the input, or the terminal until Ctrl-D (`cat > file` creates a file by typing) |
| `touch <file...>` | create empty files (an existing file is left as it is: there are no timestamps) |
| `mkdir [-p] <dir...>` | create directories; `-p` also the missing parents, and no error if it exists |
| `rmdir <dir...>` | remove empty directories |
| `rm [-rf] <path...>` | remove files; `-r` directories with their contents, `-f` no error for a missing file. `rm -r /` is refused. A symbolic link is removed, not what it leads to; `link/` is refused, and so is a path that ends in `.` or `..` (`rmdir` and `mv` too). |
| `cp [-r] <src...> <dst>` | copy files; several sources need a directory as `dst`; `-r` (or `-R`) copies directories (at most 10 levels deep). Copying a file onto itself or a directory into itself is refused. On SenFS a copy shares the blocks of its source, so it takes almost no space until one of the two is written (littlefs copies the data). A named link to a file is followed; `-r` leaves links out with a message and replaces a link at the destination instead of writing through it. |
| `mv <src...> <dst>` | rename, or move into the directory `dst`. To another volume (`/volumes/...`) the data is copied to `<dst>.part`, flushed and renamed, and only then is the source removed; mode and owner (as root) are kept, times are not. A symbolic link cannot go to another volume. |
| `stat <path...>` | size, type, permissions and owner; of a symbolic link, the link itself and where it leads |
| `df` | filesystem usage in 1K blocks |
| `du [-s] [path]` | disk usage in KB of each directory below `path`; `-s` only the total. Directories more than 12 levels down are not entered: a message names each and the status is 1. |
| `find [path...] [expression]` | a program: walk a tree and test every entry, see [text-tools.md](text-tools.md) |
| `mount` | list the mounted filesystems |
| `chmod [-R] <octal> <path...>` | change permissions |
| `chown [-R] <user>[:<group>] <path...>` | change the owner (root) |
| `basename <path> [suffix]` | last component of a path, optionally without a suffix |
| `dirname <path>` | the path without its last component |
| `vi <file>` | a small `vi` (see `shell/vi.c`); it draws on the terminal's alternate screen where there is one |

`-R` (or `-r`) changes a directory and everything in it, with the same mode or owner for files and directories.
A link that is named is followed. Below it only real directories are entered and only files and directories are
changed; devices and symbolic links are left alone. It goes 10 levels deep and up to the longest path (127
bytes); what is beyond is named in a message. A failure is reported and the rest is still changed, with status
1. `/` itself is refused. A mode that keeps the owner out of a directory (`chmod -R 600`) is set on the
directory after what is in it, any other mode before.

## Archives

These are programs, not kernel commands; options and limits are in [archive-commands.md](archive-commands.md).

| Command | Description |
|---|---|
| `tar -c\|-x\|-t [-vz] [-f file] [-C dir] [file...]` | create, extract or list tar archives, gzip included |
| `gzip [-cdfk] [file...]`, `gunzip`, `zcat` | compress and unpack `.gz` files and streams |
| `zip [-r] archive.zip file...` | create a zip archive |
| `unzip [-l] [-o] [-d dir] archive.zip` | list or extract a zip archive |

## Comparing, patching and other small tools

`diff`, `patch`, `cmp`, `expr`, `realpath`, `readlink`, `mktemp`, `base64`, `md5sum`, `sha256sum`, `pgrep` and
`pkill` are programs, and `timeout` is part of the shell: see [text-tools.md](text-tools.md).

## Text tools

| Command | Description |
|---|---|
| `echo [-n] [-e] [text...]` | print the arguments. `-n` no newline. `-e` escapes: `\n \t \r \a \b \e \f \v \\`, `\0NNN` (octal), `\xHH` (hex), `\c` (stop output). |
| `printf <format> [arg...]` | `%s %c %d %i %u %x %X %o %%`, `%b` (argument with escapes), with flags `-` `0` and a width (`%5d`, `%-8s`, `%05d`); the same escapes as `echo -e` in the format. The format is used again while arguments remain. A bad number prints a message and counts as 0. |
| `head [-n N] [-c N] [file...]` | the first N lines (default 10) or bytes; `-N` is short for `-n N`. Stops reading as soon as it has them. Several files get `==> name <==` headers. |
| `tail [-f] [-n [+]N] [-c N] [file...]` | last lines or bytes; `-n +N` from line N on; `-f` then goes on printing what is added to the file, until Ctrl-C |
| `wc [-lwc] [file...]` | count lines, words, bytes; no option: all three. Several files: one line each and a `total`. |
| `grep [options] pattern [file...]` | a program: print the lines that match a regular expression, see [text-tools.md](text-tools.md). Status 0 match, 1 none, 2 error. |
| `awk [-F sep] [-v a=b] program [file...]` | a program: the awk language, see [awk.md](awk.md). |
| `sed [options] script [file...]` | a program: the stream editor, with `-i` for editing files in place, see [text-tools.md](text-tools.md). |
| `sort [-rnfu] [-t c] [-k f[.c][nrfb][,f[.c]]] [-o file] [file...]` | sort lines: `-r` reverse, `-n` numbers (with a fraction), `-f` either case, `-u` one of equal lines (the first of those that `-k`, `-n` or `-f` call equal, else only identical lines are); `-k` by field (up to 4 keys), `-t` the field separator, `-o` the output file |
| `uniq [-cdu] [file]` | collapse equal adjacent lines. `-c` prefix the count, `-d` only repeated lines, `-u` only lines that are not repeated. |
| `cut -f LIST [-d C] [-s]` / `cut -c LIST` / `cut -b LIST` `[file...]` | select fields (delimiter tab, or `-d C`; `-s` skips lines without the delimiter) or characters (= bytes). LIST like `1,3-5,7-`, at most 16 parts. |
| `tr [-cds] <set1> [set2]` | translate the input: sets are characters, ranges `a-z`, escapes `\n`, classes `[:upper:] [:lower:] [:digit:] [:alpha:] [:alnum:] [:space:] [:punct:]`. `-d` delete, `-s` squeeze repeats, `-c` complement of set1. |
| `tee [-a] [file...]` | copy the input to the output and to up to 8 files; `-a` append |
| `seq [-s sep] [first [step]] <last>` | print numbers; the step may be negative |
| `yes [text]` | print `y` (or the text) until the reader stops |
| `hexdump [-C] [-n N] [file]` | offset, 16 hex bytes and text per line; `-n` only N bytes |
| `xxd [-p] [-l N] [file]` | `offset: hhhh hhhh ...  text`; `-p` plain hex, `-l` only N bytes |

## System, users, time

| Command | Description |
|---|---|
| `devtools [install [rust] [folder] \| remove]` | gcc, make, Python, git and bash from Debian, and with `rust` the Rust toolchain, into `/usr`; installing and removing need root ([developer-tools.md](../packages/developer-tools.md)) |
| `help` | list all commands, apps, builtins and the language |
| `ps` | tasks: PID, UID, priority, state, stack used/size, CPU time, name |
| `top [-n count]` | CPU share per task, refreshed every second; any key ends it |
| `free [-b]` | kernel heap: total, used, free, largest free block, in KiB (`-b` bytes) |
| `battery` | battery, charger and lid, as `/proc/power` shows them ([pc-boot.md](../platforms/pc-boot.md#battery-charger-and-lid)) |
| `sensors` | temperatures and fan speeds, as `/proc/sensors` shows them ([pc-boot.md](../platforms/pc-boot.md#temperatures-and-fans)) |
| `uptime` | time of day (once known), time since boot, number of tasks |
| `uname [-a\|-s\|-n\|-r\|-v\|-m]` | system name, node, release, build date, machine |
| `hostname` | the name in `/etc/hostname`, or `meoos` |
| `meoinfo` | the MeoOS cat and, next to it: `user@host`, system version, the c3 kernel and its build, uptime, installed packages, shell, screen resolution, CPU, graphics adapters, memory and disk used / total. A terminal narrower than 72 columns gets the text alone; colour only on a terminal (a pty, or SSH with a terminal). The GPU and disk rows are left out when there is nothing to show |
| `whoami`, `id [user]` | the current user; user and group IDs |
| `which <command...>` | `name: shell builtin` for a builtin, `/bin/name` for a command or app, the path of the file for a program (`/system/apps/name`; where one program answers to several names, the path ends in the name asked for and runs as that), `name: installed package` for a package; status 1 if one is not found. The order is the order in which the shell looks a name up. |
| `kill [-9] <pid>` | end a task (your own; root: any except the first two). There are no signals: `-9` is accepted and means the same. |
| `sleep <seconds>` | pause; fractions allowed (`sleep 0.5`), at most one day |
| `date [-u] [-s "YYYY-MM-DD HH:MM:SS"]` | print the time (`-u` UTC), or set it (root) |
| `clear` | clear the screen |
| `dmesg` | the kernel log |
| `su`, `passwd`, `useradd`, `userdel` | see [security.md](../security/security.md) |
| `reboot` | restart (root) |
| `module [install <file> \| remove <name>]` | driver modules (root; only in a build with `MODULES=1`): [driver-modules.md](../drivers/driver-modules.md) |
| `burn [seconds]`, `crash` | scheduler and exception tests (root) |

Network commands (`ifconfig`, `ping`, `nslookup`), services and packages have their own pages. `wget` is a program
(HTTP and HTTPS), described in [https.md](../network/https.md#shell).

## Scripts

| Command | Description |
|---|---|
| `test <expr>` / `[ <expr> ]` | `-e` exists, `-f` file, `-d` directory, `-s` not empty, `-n` / `-z` string not empty / empty, `a = b`, `a != b`, `-eq -ne -lt -le -gt -ge` for integers, `!` in front negates. Status 0 true, 1 false, 2 error. |
| `true`, `false` | status 0, status 1 |
| `xargs [-n N] [cmd]` | run `cmd` (default `echo`) with the words of the input as arguments; `-n N` at most N per run |
| `time cmd` | run `cmd`, then print `real 0m0.123s` on the error stream |
| `env`, `set` | list the variables |
| `export NAME[=value]`, `unset NAME` | set and remove a variable |
| `read NAME...` | one line of the input into variables. A line of more than 2111 bytes is an error (status 1), not cut. |
| `shift [n]`, `set -- args` | positional arguments |
| `sh file [args]`, `sh -c 'cmds'`, `. file` | run a script in a shell of its own, or in this one |
| `history [-c]` | the typed lines, saved for the next session ([shell.md](shell.md#history)); `-c` removes them |
| `exit [n]`, `logout`, `break`, `continue`, `:` | |

## Shell features (summary)

Details and limits are in [shell.md](shell.md).

| Feature | Syntax |
|---|---|
| pipeline, up to 8 stages, 16 KB block pipes | `a \| b \| c` |
| sequence and conditions | `a ; b`, `a && b`, `a \|\| b` |
| background | `cmd &` |
| output | `> file`, `>> file` |
| input | `< file` |
| errors | `2> file`, `2>> file`, `2>&1`, `>&2` |
| wildcards (results sorted) | `*`, `?`, `[a-z]`, `[!a]`, in any path component |
| command substitution | `$(cmd)`, `` `cmd` `` |
| home directory | `~`, `~/path` |
| variables | `NAME=value`, `$NAME`, `${NAME}`, `$?`, `$#`, `$0`..`$9`, `$@`, `$*` |
| arithmetic | `$((a + b * 2))` |
| quoting | `'...'`, `"..."`, `\x` |
| control | `if/elif/else/fi`, `while`, `until`, `for ... in`, `break`, `continue` |
| history | Up/Down keys, `history` |

## Removed commands

`blink`, `button` and `i2ctemp` were examples for a board with GPIO and I2C. The ARM64 target has no
such hardware, so they were removed together with their sources in `apps/`.

## Performance

**Not measured yet.** The before/after numbers need a quiet host: QEMU emulates the CPU, and on a busy
machine the same command varied by more than a factor of two between repeats, so no table is given here.

What was changed for speed: the text tools read and write 32 KB blocks instead of single characters,
find line ends a machine word at a time, never allocate per line, and pipes move 16 KB blocks between
stages; `grep` searches plain text with a Horspool search over whole blocks; `head` stops reading as
soon as it has its lines; `wc -c` on a file asks for the size only; `sort` is a merge sort over one
block of memory (before, it refused inputs over 4 KB).

How the numbers will be taken (`tests/shell-perf.py`, the details are at the top of the script):

1. `tests/shell-perf.py prepare` boots the image on a fresh 256 MB disk and creates `/tmp/f1`, `/tmp/f10`
   and `/tmp/f50`: 1, 10 and 50 MB of text in 61-byte lines of random hex digits.
2. `tests/shell-perf.py run --kernel NEW --base OLD` boots the new image and an image built from the
   commit before this work, each on its own copy of that disk, and runs `cat`, `wc`, `wc -l`, `grep`
   (plain text, `-i`, regular expression), `head`, `tail`, `cut`, `tr`, pipelines of 2 and 4 stages,
   `sort` and `cp` on each file. The two systems take turns command by command, so both see the same
   load on the host.
3. A time is the wall-clock time on the host from sending the command line on the serial console to the
   return of the prompt (about 60 ms of console overhead included), the best of 3 runs. The report ends
   with how far the slowest repeat was from the best one, which is the measure of the noise.

The numbers only compare two images on the same host; they say nothing about real hardware.

## Known gaps

Not implemented, in rough order of how often they are missed:

- **Shell:** here-documents (`<<`), `case`, functions, `( )` and `{ }` groups, `!` as an operator, `wait`,
  `jobs`, `fg`, `$!`; word splitting of variables; redirection of a whole loop. Variables are not
  inherited by commands (there is no environment). See "Differences" in [shell.md](shell.md).
- **grep:** back-references, `--include`/`--exclude`, binary-file notices (see [text-tools.md](text-tools.md)).
- **sort:** `-h`, `-M`, `-V`, `-c`, `-m`, `-s`; inputs larger than free memory (no external merge).
- **tail:** `-F`, `-f` on more than one file or a pipe, and more than the last 32 KB (an error when asked for, see above).
- **ls:** `-R`, `-h`, `-t`, `-1`, column alignment, dates (the filesystem keeps no timestamps, which is
  also why `touch` does not update one and `stat` shows none).
- **find:** no `-newer`, `-mtime`, `-perm`, `-user`; `-exec` starts programs only (see [text-tools.md](text-tools.md)).
- **UTF-8 in the text tools:** they work on bytes. `cut -c` and `tr` take a character of several bytes
  apart, `wc` has no `-m` (`grep` does take whole characters),
  `sort` orders by byte value (which is code point order for UTF-8), `ls` does not align columns.
  Typing, file names and wildcards do handle whole characters (see [shell.md](shell.md), "Typed text").
- **vi:** ASCII only: other characters cannot be typed and are shown as `?`.
- **kill:** no signals and no job control; a task is ended, it cannot catch anything.
- **ps:** no options; it always lists every task.
- **date:** no output format (`+%Y...`).
- `du` is an app: it prints its errors on
  their output, not on the error stream.
- Commands that still print errors on their output: the system, user, time and network commands.

## Tests

`tests/shell-commands.sh` builds the ARM64 image and runs `tests/shell-commands.py`: it boots the image
in QEMU without a window, types 261 command lines on the serial console and compares the output with the
expected text. It covers the language, every command above with its options, and the error cases (missing
file, bad option, unclosed quote, pipe into a missing command, limits). The transcript is written to
`build-arm64/shell-commands.log`. Run one group with `-k TEXT` (only command lines containing TEXT).
