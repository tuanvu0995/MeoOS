# msh

msh is the first version of the MeoOS shell as a separate Rust user process. Start it with `msh` from the
existing shell. `exit` returns to the caller. `msh -c 'commands'` runs a command line, and `msh file [args...]` reads a
script with positional arguments. The existing kernel shell remains responsible for starting sessions.

```
 terminal / existing shell
           |
        msh process
           |
   editor and history
           |
   parser -> expansion -> builtins
                         |
                  process adapter
                         |
                child processes
```

## Language

The parser builds a list of pipelines with conditional execution and ordered redirections. It supports
single and double quotes, escapes, `~`, path wildcards, variables, `$?`, `$(...)`, `; `, `&&`, `||`, `|`,
`<`, `>`, `>>`, `2>` and `2>&1`. Variables are not split into words. Wildcards in variable values are
literal. An unmatched wildcard remains unchanged.

The builtins are `cd`, `pwd`, `exit`, `export`, `unset`, `history`, `echo`, `test`, `[`, `true` and `false`. An assignment such as
`NAME=value` sets a shell variable. Exported variables are passed to children. The system supplies the
identity and application data variables. Program lookup searches the exported PATH, using
`/system/apps` when PATH is absent.

The shell can start programs installed as processes. Commands implemented only in the kernel shell,
including some everyday file and text commands, are unavailable until the loader provides aliases
for their programs. The file commands in shtools use loader aliases described in
[text-tools.md](text-tools.md). The original shell still provides its own commands.

## Interactive input

The editor accepts UTF-8, moves over combining marks with their base character, and uses terminal width
for wrapping. Arrow keys, Home, End, Backspace, Delete, Ctrl-A/E/D/F/K/L/U/W and Tab are supported.
Up and Down browse history. Right or End accepts a history suggestion. Tab completes names and paths.
History is stored in `~/.msh_history` with mode 0600. Lines beginning with a blank and consecutive duplicates
are omitted. History retains up to 200 lines and 8192 bytes in memory. The file is
compacted after it exceeds 16384 bytes. With `HIGHLIGHT=0`, suggestions are neither shown nor accepted.
Ctrl-C interrupts the foreground pipeline and leaves the shell running.

The shell forwards keyboard input to the first process in a foreground pipeline and waits for child
events and pipe readiness. Ctrl-D closes the input pipe after pending bytes have been sent. Forwarded
input has no terminal echo or line editing, and programs that require a terminal cannot use this pipe
as a terminal. The terminal handoff is planned once foreground process groups and terminal signal
delivery are available. A direct handoff currently leaves Ctrl-C unable to stop a sleeping child.
The operating system still applies its process-start rules.

## Source and checks

The `rust/msh` library uses `no_std` and `alloc`. Its `Sys` trait separates system operations from the
parser and editor. The MeoOS adapter is in `rust/c3apps/src/msh_os.rs`, with the program entry in
`rust/c3apps/src/bin/msh.rs`. The build discovers the program from its filename.

Run `cargo test --release` in `rust/msh` for host tests. Build the image with
`make SOC=qemu-pc BUILD=build-msh` or `make SOC=qemu-virt BUILD=build-msh`. The QEMU test is
`ARCH=amd64 C3_SMP=4 tests/run.sh msh`.

**Planned:** functions, arrays with one-based indexing, conditionals, loops, `case`, `[[ ]]`, here-documents,
aliases, `~/.mshrc` and job control. msh does not read `.zshrc` or promise zsh script compatibility.
