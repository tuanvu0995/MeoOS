# The MeoOS shell

The shell is a small Bourne-style interpreter (`shell/sh_interp.c`, `shell/sh_pipe.c`). It is used by the
console, by `ssh host command`, by `cron` and `init` (through `shell_spawn`) and by scripts. It is **not** a
complete POSIX shell: this page lists what it does and, in the last sections, every limit and difference.
The commands themselves (`ls`, `grep`, `sort`, ...) are described in [shell-commands.md](shell-commands.md).

## The language

```
cmd arg ...                  run a command (builtin, command, app or installed package)
a | b | c | d                pipeline: every stage is a task, connected by 4 KB pipes
a ; b                        sequence             a && b   run b if a succeeded      a || b   run b if a failed
cmd &                        run in the background (prints [pid])
cmd > file    cmd >> file    redirect the output of the LAST stage of a pipeline
cmd < file                   the FIRST stage reads the file as its input
cmd 2> file   cmd 2>> file   error messages go to the file;  2>&1: to where the output goes;  >&2: output to the errors
*.txt  ?.c  [a-z]*  */*.c    wildcards, in any part of a path; a pattern that matches nothing stays as typed
~  ~/dir                     the home directory
$(cmd)  `cmd`                the output of cmd (without trailing newlines); unquoted it is split into words
NAME=value                   set a variable        $NAME ${NAME}   use it
$? $# $0 $1..$9 $@ $*        status of the last list, number of arguments, script name, arguments
$(( expr ))                  integer arithmetic: + - * / % ( ) and unary -, comparison is done with test
if list; then ...; elif list; then ...; else ...; fi
while list; do ...; done     until list; do ...; done     for NAME in words; do ...; done
break  continue  exit [n]
# comment                    to the end of the line
```

Quoting: `'...'` keeps everything; `"..."` keeps spaces and still expands `$`; `\x` quotes one character
(inside `"..."` only `\"`, `\\`, `\$` are escapes). Quotes are removed before the command sees its arguments,
so `echo "a  b"` prints `a  b`.

A list is a pipeline, or several joined by `&&` `||`. The exit status of a pipeline is the status of its last stage.
Statuses: 0 ok, 1 failed, 2 usage or syntax error, 126 not allowed, 127 not found, 130 interrupted (Ctrl-C).
`ssh host 'cmd'` returns the status of the command line to the ssh client.

The status of `while`, `until` and `for` is that of the last command their body ran, and of `if` that of the last
command of the branch taken; it is 0 if no body or branch ran.
If output redirected with `>`, `>>`, `2>` or `2>>` could not be written completely (the disk is full, for
example), the shell prints `-sh: write error: ...` and a command that would have returned 0 returns 1. This
includes an error that only shows when the file is closed. A pipe whose reader has left is not an error.

In a pipeline, lost output ends the stage that wrote it: a command in the last stage stops at the failed write to
the redirected file, its input is closed, and the stages in front of it stop as for a reader that left. `tee`
stops at the first write error, also on one of its own files, and the pipeline then does not return 0 even when
`tee` is not the last stage. A script that loops in a stage is not stopped by this; press Ctrl-C.

Multi-line blocks can be typed at the prompt (the prompt becomes `>`); a block is checked for syntax errors
before anything of it runs, in scripts too: a script with an error in line 40 does nothing at all.

### Builtins

`:` `exit [n]` `logout` `break` `continue` `export NAME[=value]` ([environment](#environment))
`unset NAME` `set` (lists variables) `set -- args` (sets $1..) `shift [n]` `read NAME...` (one line from the pipe, or
from the terminal) `. file` / `source file` (run in the current shell, variables and $1.. are shared)
`sh file [args]` (own variables) `sh -c 'commands'` `cat file | sh` `history` `env` (same as `set`)
`time cmd` (prints `real 0m0.123s` on the error stream) `timeout duration cmd` and `watch [-n s] cmd` ([text-tools.md](text-tools.md))
`xargs [-n N] [cmd]`.

Other commands that mostly serve scripts: `test` / `[` (`-e -f -d -s -n -z`, `= !=`, `-eq -ne -lt -le -gt -ge`,
`!` as an operand: `test ! -d x`), `true`, `false`. The text tools read their input (a pipe or `< file`) when
they have no file argument.

### Environment

Programs (not the commands built into the shell) get the shell's **exported** variables:

- `export NAME=value` or `export NAME` marks a variable; a later assignment keeps the mark and `unset` removes
  both. A plain `NAME=value` stays in the shell.
- `NAME=value cmd` exports the variables for `cmd` only and puts the old values back.
- `PATH` is `/system/apps` until it is set, and is always handed on. The shell itself does not search it to
  find a command.
- `sh file`, `sh -c` and `... | sh` start with a copy of the exported variables; `su` does not.
- The program loader sets `USER`, `HOME`, `C3_APPDATA` and `XDG_CACHE_HOME` itself and ignores exported ones.

## Error stream

Every tty has an error stream next to its output (`struct tty.err`, `tty_err()`): the shell's own messages, usage
lines and the messages of the commands in `shell/cmd_fs.c` and `shell/cmd_text.c` go there. In a pipeline they
therefore reach the terminal, not the next stage, unless `2>&1` is given. Commands that still print errors with
`tprintf()` or `printf()` (apps, and the user, system and network commands) write them to their output.

Sound commands (`beep`, `play`, `record`, `volume`) exist only in a build with `AUDIO=1`:
[audio-design.md](audio-design.md#commands-and-procaudio).

`brightness [0-100]` shows or sets the screen's brightness where the display driver controls the backlight (the
Gen8 Intel driver on an eDP panel, [mbp2015-plan.md](../platforms/mbp2015-plan.md), stage G2b); it never goes below 5 %.

Scripts of this shell are plain files; run them with `sh file`. A file with a `#!` line and the execute bit can
also be run by its path: the program named on that line runs it
([kernel/memory-and-exec.md](../kernel/memory-and-exec.md#scripts)). The built-in shell is not such a program.
Write one from the shell itself: `echo 'echo hello $1' >> /root/hi.sh`, then `sh /root/hi.sh world`.

## Ctrl-C

Ctrl-C stops a pipeline (all stages are killed), a loop, or a script, and the status is 130. Keys typed while a
pipeline or a loop runs are not kept for the next prompt (no type-ahead). Killing a single stage from another
session (`kill pid`) ends its pipes, so the stages around it finish; the pipeline still waits for the other stages.

## The title of the terminal

Before each prompt, on a pseudo-terminal or SSH with a terminal, the shell sends the current directory (home
shown as `~`) as the title, `ESC ] 2 ; title BEL`, which a terminal shows on its window or tab. Control
characters and bytes that are not UTF-8 are left out, and a path over 64 bytes keeps its end, after `...`.
The serial console, pipes, scripts and `ssh host command` get nothing.

## Typed text: UTF-8

What is typed at the prompt, at a prompt of a command (`login`, `passwd`, `read`, an app that reads a
line) and into `cat` reading the terminal is UTF-8 (`sdk/lib/utf8.c`, the "typed text" functions in
`shell/shell.c`).

- A character may arrive in pieces; it is taken when it is whole. A key below 0x80 always counts as that
  key, so an unfinished character can never swallow what is typed after it.
- Bytes that are not well-formed UTF-8 are dropped and leave the line as it is: stray continuation bytes,
  overlong forms, surrogates, values above U+10FFFF, and the C1 control characters (U+0080 to U+009F).
- Backspace removes one letter: a character together with the combining marks that follow it, so
  Vietnamese works both as precomposed letters and as a base letter with marks. It rubs out as many
  columns as the letter takes: 0 for combining marks, 2 for wide East Asian characters and emoji, 1
  otherwise (`utf8_width()` in `sdk/lib/utf8.c`, tables made from the Unicode 13.0.0 data; the Terminal app
  uses the same function, so both agree).
- A line holds 2111 bytes, not 2111 characters. A character that does not fit any more is refused whole.
- A password prompt takes the same characters, shows nothing, and removes whole letters on backspace.
- A password prompt has backspace only; the keys of the line editor below belong to the command prompt.
- In wildcards `?` and a `[set]` stand for one whole character, and ranges in a set go by code point
  (`[à-ÿ]`). The same holds for `?` in `find -name`.

Words, quotes and variables work on bytes and only look for ASCII characters, so any UTF-8 text passes
through them unchanged; variable names are ASCII. The text tools count and cut bytes (see
[shell-commands.md](shell-commands.md), "Known gaps").

## The line editor

Keys at the command prompt (`readline()` and the functions before it in `shell/shell.c`):

| Key | Does |
|---|---|
| Left, Right (Ctrl-F) | move by one letter (a character with its combining marks) |
| Home, Ctrl-A; End, Ctrl-E | to the start, to the end of the line |
| Backspace | remove the letter before the cursor |
| Delete, Ctrl-D | remove the letter under the cursor (Ctrl-D on an empty line logs out) |
| Ctrl-W | remove the word before the cursor (words are separated by blanks) |
| Ctrl-K | remove from the cursor to the end |
| Ctrl-U | remove the whole line |
| Ctrl-L | clear the screen and show the line again |
| Up, Down | the previous, the next history line ([History](#history)) |
| Ctrl-C | give the line up |
| Tab | complete the word before the cursor; a second Tab lists the choices |
| Right, End, Ctrl-E, Ctrl-F at the end of the line | take the grey suggestion |
| Ctrl-Right, Alt-Right at the end of the line | take one word of the grey suggestion |

Text is inserted at the cursor. Accepted key sequences: `ESC [ A B C D H F`, `ESC O A B C D H F` (the
application cursor key forms, which a program that was killed may have left switched on), `ESC [ 1 ~`
and `ESC [ 7 ~` (Home), `ESC [ 4 ~` and `ESC [ 8 ~` (End), `ESC [ 3 ~` (Delete). A modifier parameter is
read over (`ESC [ 1 ; 5 D`, Ctrl-Left, moves like Left; `ESC [ 1 ; 5 C` takes a word of the suggestion); any
other sequence is read to its end and ignored. There is no search in the history and no undo.

### Colours and suggestions

The prompt colours the line while it is typed and shows a grey suggestion behind it, where the terminal is
known to take ANSI colours: a pseudo-terminal (the Terminal app) and SSH with a terminal. The serial console
and SSH without a terminal stay plain. The variable `HIGHLIGHT` overrides this: `HIGHLIGHT=1` turns it on (on
the serial console also set `COLUMNS`), `HIGHLIGHT=0` off; put it in `/etc/profile` to keep it. Scripts,
pipes, `ssh host command` and lines that a command reads are never coloured.

| Part of the line | Colour (SGR) |
|---|---|
| a command that exists, a keyword | green (32) |
| a command that does not exist (a name still being typed that could become one is not marked) | red (31) |
| quoted text | yellow (33) |
| `\| \|\| && ; & > >> < 2> 2>&1 >&2 $( )` | cyan (36) |
| variables | magenta (35) |
| an argument that names a file or directory that exists | underline (4) |
| a comment | blue (34) |
| the suggestion | bright black (90) |

The colours are the terminal's own, so its theme decides how they look.

The **suggestion** is the newest history line that starts with what is typed; without one, the rest of the
first command name, option or path (in byte order) that starts with the last word. It is shown when the cursor
is at the end, never goes past the end of the row, and is only text on the screen: Enter runs what was typed.

**Tab** completes command names (builtins, keywords, commands, programs, installed apps), paths (also inside
quotes and after `~/`) and the options of `ls rm cp mv mkdir grep sort uniq head tail wc cut tr tee echo
uname date kill xxd hexdump`. Special characters in a name are escaped. A directory gets `/`, anything else
that is complete gets a blank. A Tab that arrives together with more input (pasted text) does nothing.
Limits: one directory is read once per prompt, at most 512 entries and 2 KB of names (with more, only what
certainly matches is inserted); a list shows 60 choices; names with control characters or bytes that are not
UTF-8 are never offered. A line continued at `> ` is coloured on its own, without the lines before it.

The sequences the line editor writes: `ESC [ 0 m`, `ESC [ 31..36 m`, `ESC [ 4 m`, `ESC [ 90 m`; `ESC [ J`;
`ESC [ n A` (up), `ESC [ n B` (down), `ESC [ n C` (right), backspace, CR, LF; Ctrl-L writes `ESC [ 2 J` and
`ESC [ H`. Without colours it writes the same as before, without any `m` or `B`.

Screen handling without colours: typing and backspace at the end of the line write only the character or
backspace-blank-backspace. Every other change repaints the line: back to the start of the prompt, prompt
and line, clear what follows, cursor into place, using only carriage return, cursor up and cursor right.
On a terminal whose width is known (a pseudo-terminal, as the Terminal app gives; `tty_winsize()`) this
is correct for a line that wraps at the edge of the screen, also for backspace across the edge and for a
wide character that does not fit at the end of a row. No terminal mode is switched on or needed for it
(reverse wraparound is not used). The width of a pseudo-terminal is looked at again with every key, so a line
is repainted rightly after the window was resized. SSH tells the width of its terminal when the session starts
and when it changes. A terminal that cannot tell its width (the serial console) is
taken to be as wide as the variable `COLUMNS` says (`COLUMNS=80`; at least 20). Without it the editor
takes the line not to wrap: editing a line longer than the screen then shows it wrongly, though what is
run is always the line as edited.

`tests/shell-wrap.py` checks the wrapping: it sets `COLUMNS=20` on the serial console, types and edits
lines longer than that, feeds everything the shell writes to a small model of a terminal and compares
the model's screen and cursor with where the text and the cursor should be (14 cases: a long command,
insert in its middle, backspace across the row edge, Home and End, text ending exactly at the edge, a
wide character at the edge, a short history line after a long one, Ctrl-K and Ctrl-U). With `--colour` it
runs the same cases with colours and suggestions on. `tests/cases/24_shell_suggest.py` checks those.

With colours the screen is remembered and only what differs is written (`shell/view.c`): a letter that
changes no colour is one byte. Nothing is drawn while more input is waiting. The scanner behind the colours is
`shell/highlight.c`, suggestions and Tab are `shell/complete.c`.

## History

A line typed at the prompt of an interactive shell is recorded when it is run, and saved for its user in
`$HOME/.sh_history`, so that later sessions have it, for Up and Down, for the suggestion and for `history`.
`history -c` removes it, in this session and on disk.

- Not recorded: a line that starts with a blank (the way to keep a secret that is part of a command out), a
  repeat of the line before, a command of several lines, what a script or `ssh host command` runs, and what a
  command reads itself (passwords, `read`): that never passes through the prompt.
- A session holds the newest 200 lines, 8 KB of them together. The file grows to 16 KB and is then rewritten,
  through `.sh_history.tmp`, with the newest 8 KB.
- The file has mode 0600 from its creation. A file of another user at that place, or something that is not a
  file, is left alone and nothing is saved.
- It is read once, when the session starts: lines that another session of the same user adds later show up in
  the next one. Each line is appended with one write, under a lock that all sessions share.
- With a full or read-only disk the shell works as before and the history stays in memory.

## Typed text in memory

A password typed at a prompt (`login`, `su`, `passwd`) is read without echo straight into the buffer of the
command that asked; it never passes through the line editor, so it cannot enter the history. The command
wipes that buffer with `crypto_wipe()` on every way out, also when the prompt is left with Ctrl-C.
The state of an interactive session (the line being edited, the history lines, the variables, what is
on the screen, the suggestion and the file names read for completion) lives
in one block that is wiped and freed at logout. The saved history is on the disk as plain text, readable by its
user (and root).

## Limits

| What | Limit |
|---|---|
| a typed line | 2111 bytes (the line editor accepts no more; a longer script line is rejected with `command too long`, not tested with every kind of line) |
| a multi-line block typed at the prompt | 1024 characters |
| words in one command line (pipeline) | 128 (ARGV_MAX); their characters together 4096 after expansion (wildcards included) |
| pipeline stages | 8 |
| output of one `$(command)` | 2048 bytes |
| wildcards | 6 path components with wildcards in one word, a resulting path up to 1022 bytes: more is an error; a pattern of 1024 bytes or more is taken as plain text |
| a variable's value | 255 bytes (any file name) |
| `read` | a line of 2111 bytes; a longer one is an error |
| `find`, `du` | 12 directory levels; a deeper directory is named in a message and not entered |
| arguments of an app or a program | no limit of its own below the 128 words and 4096 characters of a command line; a program checks what it accepts when it starts |
| nesting of if/while/for in one script | 6 |
| nesting of scripts (`sh` in `sh`, `.` in `.`, `$(...)` in `$(...)`) | 6 levels counting the typed line, so 5 inside each other |
| variables | 24 per shell, names up to 63 characters, values up to 95 |
| positional arguments | 9 (`$1`..`$9`), 160 characters together |
| words of a `for` list | 120 characters together |
| script file | 8192 bytes |
| `sort` | the input must fit in free memory (input + 8 bytes per line) |
| `tail` | keeps the last 32 to 64 KB of its input; asking for more is an error (it prints what it has) |
| pipe between stages | 4 KB; a fast writer waits for a slow reader, so memory stays constant |

The stack of a task that runs an interactive shell (console, pseudo-terminal, SSH) is 16 KB (`SHELL_STACK`).
A task that may run a program gets 16 KB too (`PROC_KSTACK`), because the program uses that stack in its
system calls: every `cmd &`, cron line and service, except a line that is one built-in command with no `;`, `&`,
`|`, `$`, `(` or backquote (8 KB; `su &` has 16 KB), and every pipeline stage that runs a program, `sh`, `.`,
`source`, `time`, `xargs` or `su` (a command's table entry may ask for more than 8 KB). `su` runs its shell on the stack it was typed on, about 1.6 KB a level, and says
`su: too many shells inside each other` when there is no room for another one. What only the prompt needs
(line editor, completion, history file) is not on the stack while a command runs; large buffers are on the heap.
Everything big (the interpreter state of every script level, pipes) is on the heap.
A pipeline needs a few KB of heap and one task per stage (the task table has 24 entries).

## Differences from a real Unix shell

- No here-documents (`<<`), no file descriptors other than `<`, `>`, `2>`, `2>&1`, `>&2`.
- `2>` and `2>&1` apply to every stage of a pipeline (there is one error stream per command line).
- `$(cmd)` runs in the current shell, not in a subshell: a variable it sets or a `cd` in it stays.
  `exit` inside ends only the substitution.
- Wildcards are not expanded in the value of a variable or in the output of `$(cmd)` (`X='*'; echo $X` prints `*`),
  and `~user` is not supported, only `~`.
- Variables are **not** word-split after expansion: `X="a b"; ls $X` passes one argument. An unquoted
  variable that is empty disappears, a quoted one stays as an empty argument. `$@` and `$*` are split into
  the arguments.
- `set` and `env` list every variable, exported or not ([environment](#environment)).
- The first stage of a pipeline has no input unless `<` is given (reading gives end of file at once); only the last stage can have `>` / `>>`.
  `done > file` (redirecting a whole loop) and `( ... )` groups, `{ ...; }` and functions are not supported.
- `!` is not a shell operator, only an operand of `test`. No `case`, no `select`, no `[[ ]]`, no `$!`, no `wait`/`jobs`/`fg`.
- Positional parameters and `set --` belong to one run of a script: at the prompt each line starts with none.
- A pipeline stage is a task of its own, but it shares the variables of the shell: `echo ok | read Z` sets `Z`
  (in a Unix shell each stage is a subshell). `cd` in a stage does not change the directory of the shell.
- `exit` in a script ends that script only; `exit` at the prompt logs out. `sh file` runs with variables of its own;
  `. file` shares them.
- A command that is not found in a pipeline does not make the pipeline fail unless it is the last stage.
- Background jobs (`cmd &`) have no terminal input and are not listed by a `jobs` builtin: use `ps` and `kill`.
- `sort` is byte order (no locale), `tail -f` does not exist.

## Tests

`tests/shell-commands.sh` boots the ARM64 image in QEMU without a window, types 261 command lines on the
serial console and compares the output: the language (quoting, variables, `&&`/`||`, pipes, every redirection,
wildcards, `$(...)`, loops, scripts), every command with its options, and the error cases (missing files, bad
options, unclosed quotes, a pipe into a missing command). See [shell-commands.md](shell-commands.md).
`tests/shell-commands.py` covers pipes, `&&`/`||`, variables, arithmetic, loops and scripts.

## Accounts

`useradd <name>`, `userdel [--delete-secrets] <name>`, `passwd [user]`, `admin` (list the administrators),
`admin add|remove <user>`, `su`, `id`, `whoami`. Root's shell on the serial console or over ssh does these
directly; any other shell is asked for an administrator and their password. Rules:
[login-lock.md](../ui/login-lock.md#administrators).
