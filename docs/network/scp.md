# Copying files with scp

MeoOS has a built-in server for the classic scp protocol (`net/scp.c`). It is started by `sshd` when the
client runs `scp -t <path>` (upload) or `scp -f <path>` (download) as an exec request.

## Always use `-O`

Since OpenSSH 9.0 the `scp` command no longer speaks the classic protocol; it uses SFTP, which MeoOS does not
implement. Without `-O` you get `subsystem request failed on channel 0` or `Connection closed`. `-O` selects
the classic protocol again. (Old scp clients that predate 9.0 need no flag.)

## Commands

    scp -O -P 22 notes.txt  user@meoos:/home/user/          # upload a file into a directory
    scp -O -P 22 notes.txt  user@meoos:/home/user/new.txt   # upload under another name
    scp -O -P 22 user@meoos:/home/user/new.txt .            # download
    scp -O -r project user@meoos:/home/user/                # upload a directory tree
    scp -O -r user@meoos:/home/user/project ./backup        # download a directory tree
    ssh user@meoos 'cat /home/user/new.txt' > copy.txt      # plain exec output is binary-safe too
    ssh user@meoos 'sha256sum /home/user/new.txt'           # compare with: sha256sum new.txt

Relative paths start in the user's home directory (`~/x` works too). Wildcards are not expanded on the device,
and only one source per upload is supported by `scp -t` as in the original protocol; downloads accept several.
`-p` is accepted but ignored (MeoOS stores no file times); in the upload direction it does keep the sent mode.
`-d` requires the target to be a directory. Use `-P` (capital) for a port other than 22.

## Behaviour

* The transfer runs with the uid/gid of the user who logged in; the filesystem enforces its permissions
  (`Permission denied` is reported by the client and the exit code is 1).
* An upload is written to a hidden temporary file `.scp<N>.tmp` in the target directory and renamed over
  the final name when complete, so an aborted or failed transfer never leaves a half-written file under the
  real name. In a directory the user may not change, an existing writable file is overwritten in place.
* The new file gets the sent mode masked with 0755 (an existing file keeps its mode); `-p` keeps the sent mode.
* Names in `C`/`D` records containing `/` or equal to `.`/`..` are refused with a protocol error.
* Free space is checked before the transfer starts, counting the temporary copy: replacing a big file by a
  new version of nearly the same size needs that much free space again (`No space left on device`).
* Directory nesting is limited to 8 levels with `-r`. Only regular files and directories are sent.
* Exec channels without a pty (what scp and `ssh host cmd` use) are binary-safe; `ssh -t` adds a pty and
  then newlines are translated to CRLF as for a terminal. The server reports the command's exit status.

## Throughput

Measured in QEMU (emulated Ethernet, not real hardware): about 190 KB/s upload and 350 KB/s download of a
300 KB file. On one real PC (gigabit Ethernet, USB 3.0 stick) development builds copied 18.5 MB/s to it and
38 MB/s from it ([status](../project/status.md#performance)).
