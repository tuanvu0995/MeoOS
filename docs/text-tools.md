# The small commands: diff, patch, cmp, expr and others

Read this when you use these commands, change them, or add one like them.

The commands below are one program, `/system/apps/shtools`, that looks at the name it was called by. The names are
aliases in the program loader (`aliases` in `proc/exec.c`). The logic is the library `rust/shtools`, which reaches
the system only through its trait `Sys` and is tested on any computer; `rust/c3apps/src/shtools_os.rs` implements
that trait for MeoOS. Regular expressions come from `rust/posixre`.

| Command | Does | Status |
|---|---|---|
| `diff [-u] [-U n] [-q] [-i] [-w] [-b] [-N] a b` | changes between two files, normal or unified; a folder stands for the file of the same name in it; `-` is the input | 0 same, 1 different, 2 trouble |
| `patch [-p N] [-R] [-s] [-d dir] [-i file] [--dry-run] [file]` | applies a unified diff | 0, 1 hunks failed, 2 trouble |
| `cmp [-s] [-l] a [b]` | byte comparison | 0, 1, 2 |
| `expr expression` | `\| & < <= = != >= > + - * / % :`, `( )`, `length`, `substr`, `index`, `match` | 0, 1 when the result is empty or 0, 2 wrong |
| `realpath [-e] [-m] [-q] path...` | absolute path without `.` and `..` | 0, 1 |
| `readlink -f\|-e\|-m path...` | the same; without an option it fails, as there are no symbolic links | 0, 1 |
| `mktemp [-d] [-q] [-u] [-t] [-p dir] [template]` | a new file (mode 0600) or folder (0700) with a random name; default `/tmp/tmp.XXXXXXXXXX` | 0, 1 |
| `base64 [-d] [-i] [-w cols] [file]` | encode, or decode with `-d` | 0, 1 |
| `md5sum`, `sha256sum [-c] [file...]` | checksums, or check a list of them; `-` is the input | 0, 1 |
| `pgrep [-filnovx] [-u uid] pattern` | the tasks whose name matches an extended expression; `-f` matches the program's path | 0, 1 none, 2 wrong |
| `pkill [-signal] [-filnovx] [-u uid] pattern` | ends them, as `kill` does; a signal is accepted and ignored | 0, 1, 2 |
| `killall [-q] name...` | ends every task with exactly that name | 0, 1 none or refused |
| `nproc` | processor cores that run | 0, 1 |
| `od [-bcdox] [-t type] [-A d\|o\|x\|n] [-N n] [-j n] [-v] [file...]` | dump; types `o x d u` of 1, 2 or 4 bytes, and `c` | 0, 1 |
| `comm [-123] a b` | compare two sorted files line by line | 0, 1 |
| `paste [-s] [-d list] file...` | join lines side by side | 0, 1 |
| `nl [-b a\|t\|n] [-w n] [-s sep] [-v n] [-i n] [file...]` | number lines | 0, 1 |
| `less [file...]`, `more [file...]` | a screenful at a time: space, `b`, `j`, `k`, `d`, `u`, `g`, `G`, `/pattern`, `n`, `q`; where the output is not on a terminal the text is copied through | 0, 1 |
| `grep [-EFHLchilnoqrsvwx] [-A n] [-B n] [-C n] [-m n] [-e p] [-f file] [pattern] [file...]` | print matching lines; basic or (`-E`) extended expressions of `rust/posixre`, `-F` plain text; a single plain word is searched in whole blocks | 0 match, 1 none, 2 error |
| `find [path...] [expression]` | `-name -iname -path -ipath -type f\|d -size [+-]n[ckM] -empty -maxdepth -mindepth -prune -print -print0 -delete -exec cmd {} ;` or `+`, with `! -a -o ( )`; default path `.`, names in byte order | 0, 1 |
| `sed [-nEs] [-i[suffix]] [-e script] [-f file] [script] [file...]` | edit a stream: `s y p P d D q Q = a i c h H g G x n N b t : { }`; addresses `n`, `$`, `/re/`, `a,b`, `a,+n`, `!`; flags of `s`: `g p i` and a number; in a replacement `& \\1 \\n \\U \\L \\u \\l \\E`; `-i` replaces each file as a whole and keeps its mode | 0, 1 wrong script, 2 file cannot be read, 4 cannot write |
| `rev`, `tac [file...]` | each line backwards; the lines from last to first | 0, 1 |
| `split [-l n \| -b n[k\|m]] [-a n] [file [prefix]]` | cut into pieces `xaa`, `xab`, ... | 0, 1 |

The pagers take their keys from the terminal behind the command also when their input is a pipe
(`SYS_TTY_OPEN`, `proc/sys_tty.c`): the shell stays the reader of the terminal and hands the keys on, so Ctrl-C
ends them like any command. In a script run by `sh file` they copy the text through.

`watch [-n seconds] command [args]` (at the prompt only, Ctrl-C ends it) is part of the shell as `timeout` is.

`timeout duration[smhd] command [args]` is part of the shell, because only the shell can end a command that is
built into it. It runs the command in a task of its own and returns 124 when the time ran out. Input that comes
from a pipe or `< file` reaches the command; the keyboard does not.

## What is left out

* **diff:** folders (`-r`), context format (`-c`), `-y`, colours. A file is held in memory, at most 64 MB. For
  two files with little in common the changes shown are correct but not the fewest.
* **patch:** only unified diffs; no `.rej` or `.orig` files: a file with a hunk that does not fit is left as it
  was. Names that are absolute or contain `..` are refused. No renames or mode changes from the diff.
* **expr:** numbers are 64-bit.
* **mktemp:** `--suffix`.
* **pgrep:** the full command line is not available, so `-f` sees the program's path only; `-u` takes a number.
* **realpath:** `--relative-to`.
* **grep:** back-references, `--include`/`--exclude`, `-z`, `-P`, binary-file notices.
* **find:** `-exec` can start programs only, not the commands built into the shell (`rm`, `cat`, ...): use `-delete`, or
  `| xargs`. No `-newer`, `-mtime`, `-perm`, `-user`; 32 folder levels.
* **sed:** the commands `r w l` and the `w`, `e`, `m` flags of `s`; the addresses `0,/re/` and `first~step`; `-z`. The
  pattern and hold space hold at most 16 MB each.
* **less:** the whole text is held in memory (at most 64 MB); no `-N`, `-S`, `F` following, or marks.

## Tests

| Command | Checks |
|---|---|
| `cargo test --release` in `rust/shtools` | every command on a file system in memory; diff and patch against the computer's own `diff` and `patch` on random files |
| `cargo test --release` in `rust/posixre` | the regular expressions, with patterns that would stall a backtracking matcher |
| `tests/run.sh 32_text_tools` | the commands in QEMU |
