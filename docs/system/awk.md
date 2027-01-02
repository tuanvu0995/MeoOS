# awk

Read this when you use `awk` on MeoOS or change it.

`awk` is the program `/system/apps/awk`, written in Rust in `rust/awk`. It is a crate of its own, not part of
`c3apps`: awk numbers are floating point, so it is built for the hardware floating point target
([rust-apps.md](../apps/rust-apps.md)). Both ARM64 and amd64 have it.

```
awk [-F separator] [-v name=value] {-f program-file | program} [name=value | file...]
```

## What works

* Patterns: expressions, `/re/`, ranges `a,b`, `BEGIN`, `END`.
* Statements: `if`, `while`, `do`, `for` (both forms), `break`, `continue`, `next`, `nextfile`, `exit`, `return`,
  `delete`, `print` and `printf` with `> file` and `>> file` (`/dev/stdout`, `/dev/stderr`).
* Expressions: every operator of POSIX awk, and `**`; associative arrays with `(a, b) in x`; user functions
  (scalars by value, arrays by reference).
* `getline`, `getline var`, `getline < file`, `getline var < file`.
* Functions: `length index substr split sub gsub match sprintf sin cos atan2 exp log sqrt int rand srand
  tolower toupper close fflush`.
* Variables: `NR NF FNR FS RS OFS ORS SUBSEP FILENAME RSTART RLENGTH CONVFMT OFMT ARGC ARGV ENVIRON`.
* Regular expressions are those of `rust/posixre` in the extended syntax. Text is UTF-8: `length`, `substr`,
  `index` and `match` count characters.

The exit status is that of `exit`, else 0; 2 for a wrong program, a run-time error or a file that cannot be used.

## What is left out

* `system()`, `print | command`, `command | getline`: there is no shell program that could run a command line.
  They stop with a message.
* The functions of GNU awk (`gensub`, `strftime`, `systime`, `asort`, ...), `RS` of more than one character (only
  its first counts), back-references in expressions.
* `ENVIRON` has only `HOME PATH USER SHELL PWD TERM LANG`, as far as they are set.
* `srand()` without a seed uses the time since boot.

## Limits

| What | Most |
|---|---|
| Program | 1 MB; statements and expressions nested 100 deep |
| Record, or string made by the program | 16 MB |
| Fields of a record | about one million |
| Nested calls of functions | 200 |

The limits of nesting keep the program within its stack of 1 MB.

## Code

| File | What |
|---|---|
| `lex.rs`, `parse.rs`, `ast.rs` | from text to the program |
| `interp.rs` | running it |
| `value.rs`, `format.rs` | values, comparison, numbers as text, `printf` |
| `io.rs` | the trait `Os` (all the program needs from the system) and the reading of records |
| `main.rs` | `Os` over the calls of a process |

The one dependency beyond this repository is `libm` (the mathematical functions `core` does not have).

## Tests

`cargo test` and `cargo test --release` in `rust/awk`. A list of programs is compared with the output of the
computer's own `awk`; the release run also checks the limits of nesting with a stack of 1 MB.
`tests/cases/36_awk.py` runs it in the OS.
