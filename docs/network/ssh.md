# SSH: server and client

MeoOS has a small SSH-2 server (`net/sshd.c`, a system service, see [services.md](../system/services.md)). Login policy lives in
`net/sshd_auth.c`. Algorithms: `curve25519-sha256` key exchange, `ssh-ed25519` host key,
`chacha20-poly1305@openssh.com`. Login with a password or with an `ssh-ed25519` key.

## Installing a key

On your computer: `ssh-keygen -t ed25519`, then print the public key without its comment:
`cut -d' ' -f1,2 ~/.ssh/id_ed25519.pub`. On the board (serial console or a password SSH session):

    mkdir ~/.ssh
    echo ssh-ed25519 AAAA...the-68-characters... >> ~/.ssh/authorized_keys

Notes:
* The shell has no quote processing: do **not** put quotes around the key, they would end up in the file.
* The shell's input line is 127 characters long and longer input is silently cut. A bare key line is 80
  characters, so run the command from inside `~/.ssh` (`cd ~/.ssh; echo ssh-ed25519 AAAA... >> authorized_keys`)
  if your command gets close to the limit. A trailing comment is allowed in the file but rarely fits.
* One key per line. Blank lines and `#` comment lines are allowed. Lines with an options prefix
  (`command="..."`, `from=...`), other key types and lines longer than 200 characters are skipped.
* The file is only used if the user's home directory, `~/.ssh` and `authorized_keys` are owned by the user
  or root and not writable by group or others. Otherwise the server logs `ignoring the keys of <user>` and
  falls back to the other methods. A fresh `mkdir` and `echo >>` as that user already satisfy this.

Check which method was used with `ssh -v host`: look for `Authenticated to ... using "publickey"`.
The server log (`dmesg`/console) has one line per login: `[sshd] alice logged in from 10.0.2.2 (publickey)`
and per failure: `[sshd] failed password for alice from 10.0.2.2`. Passwords and keys are never logged.

## When it runs
**`sshd` is off by default.** Switch it on from the console, once; the choice is kept on the disk:

    service enable sshd
    service start sshd

An installation that had SSH before this change has to do the same after the update. It is then started on demand ([services.md](../system/services.md#start-on-demand)): init holds the port, the first
connection starts the server, and 60 s after the last session it ends again. The host key is made at the
first connection, not at boot. After changing `Port`: `service restart sshd`.

## /etc/ssh/sshd_config

Created with commented defaults on first start. It must be owned by root and not writable by others,
otherwise the defaults are used. The file is re-read before every new connection, so edits apply to the next
login without a restart (open sessions stay open). Only `Port` needs a reboot. Keywords are case-insensitive;
unknown keywords and bad values are logged once and ignored.

| Option | Values | Default | Meaning |
|---|---|---|---|
| `PasswordAuthentication` | `yes`, `no` | `yes` | With `no`, only keys are accepted. Set it once your key works. |
| `PermitRootLogin` | `yes`, `prohibit-password`, `no` | `yes` | `prohibit-password`: root may log in with a key only. |
| `MaxAuthTries` | 1-20 | 3 | Failed attempts per connection. Key *queries* (no signature) are not counted. |
| `LoginGraceTime` | 1-600 s | 30 | Total time from accept to a finished login; enforced on every read and write. |
| `MaxStartups` | 1-16 | 2 | Connections that have not logged in yet; more are closed immediately. |
| `Port` | 1-65535 | 22 | Listening port. |

## Brute-force protection

* A failed attempt is answered 2 s (password) or 0.3 s (key) after the request, never sooner. Unknown users go
  through the same steps and the same password hash as known ones, so unknown user and wrong password look the
  same, also in timing (measured in QEMU: 2.09 s for both).
* Per source address (IPv4): after 5 failed attempts the address is refused at `accept()` for 30 s, then
  60 s, 120 s, ... up to 1 hour. An entry is forgotten 15 minutes after its last failure or lock, and by a
  successful login. The table has 8 entries in RAM and is lost at reboot. When it is full, a new address
  replaces an unlocked entry (the one that failed longest ago), or if all are locked the lock that ends first.
  An attacker who uses more than 8 addresses at once can therefore push entries out.
* Everyone behind one NAT address shares one entry: an attacker there can lock out the real user.
  Key logins from a locked address are refused as well.
* Secrets and MACs are compared in constant time (`crypto_verify16/32`, a XOR loop for password hashes).

## Host key

`/etc/ssh/ssh_host_ed25519_key` (32 bytes, mode 0600, owner root) is created at the first start, from the
kernel random number generator, which gives nothing before it has hardware entropy: without an entropy
source the server waits and does not start. The key is never replaced automatically. At every start:

* a key file that is not a plain file owned by root is not used and the server does not start;
* a key file that group or others can access is set back to 0600 and reported on the console. Its secret may
  have been read: delete the file and restart to get a new key (clients will then warn about the changed key).

A key made by a build from before the current generator ([network.md](network.md)) cannot be told apart
from a good one: delete it on such a disk.

## Sessions

* A session runs a shell (or one command) as the user who logged in, with that user's file permissions.
* When a session ends, the command that is running is ended and the slot is free again. With a terminal it
  is interrupted first (Ctrl-C, then ended after 5 s). Without one there is no key to send: it sees the end of
  its input, receives no extra bytes, and is ended after half a second if it still runs.
* A background job (`command &`) goes on after its session, without a terminal: what it writes is dropped and
  reading gives end of input. The memory of the session (about 10 KB; its 320 KB of buffers are given back at
  once) is kept until its last job has ended.
  Redirect the output of such a job to a file if you want it.

## Commands without a terminal

`ssh pi 'cat > file' < file`, `ssh pi cat file > copy` and anything else run without a terminal (no `-t`)
is a binary pipe in both directions:

* **Input** reaches the command byte for byte. It ends only when the client closes it (channel EOF); 0x03,
  0x04 and CR are data. Commands read it as they read a pipe or `< file`.
* **Output** is sent unchanged, without the LF to CR LF translation of a terminal. Error messages are part of
  the same stream: the server sends no separate stderr.
* The command's **exit status** is returned to the client.

With a terminal (`ssh -t`, or a login session) the input is what is typed: Ctrl-C interrupts and Ctrl-D ends
the input.

`tools/ssh-test.py <build> binary` checks this with the host's OpenSSH client.

## Keys, throughput and memory

Both sides can ask for new keys; the server does after 1 GB or an hour, so a transfer of any size stays on one
connection. A session's channel window is 256 KB: an upload moves at most that much per round trip, a download
at most the TCP send buffer, which grows up to 1 MB ([network.md](network.md#buffers-and-memory)). While a session lasts it holds
320 KB of heap for its two rings (256 KB towards the shell or command, 64 KB from it).

## Limits (read before putting it on the internet)

* No port forwarding, no sftp, no agent forwarding. At most 2 sessions at the same time.
* One cipher suite only, no negotiation fallback; clients must support chacha20-poly1305 and curve25519.
* `server-sig-algs` is not sent (only ssh-ed25519 exists, so it is not needed). RSA and ECDSA keys do not work.
* Public-key options (`command=`, `from=`) are not supported.
* The firewall's "local network only" rule looks at the source address. Behind a router that replaces it with
  its own when it forwards a port, every connection from outside looks local and is let through. Logging in
  with a key only (`PasswordAuthentication no`) still protects the machine.
* IPv4 only; the lockout table is small and per address (see above), not a replacement for a firewall or
  for `PasswordAuthentication no`. For internet use: keys only, `PermitRootLogin prohibit-password` or `no`,
  and ideally a non-default `Port`.
* The password hash is PBKDF2-HMAC-SHA256 with 5000 iterations and a 16-byte random salt, which is weak
  against offline attacks if `/etc/shadow` leaks.
* The code is self-written and has **not been independently audited**; its tests ran against the
  OpenSSH client in QEMU; on a real PC only key login and file copies have been observed.

The security review of this server on ARM64, with the recommendation on running it by default, is in
[ssh-security.md](../security/ssh-security.md), which also says what became of the findings of the first audit.

## Client

    ssh [-p port] [-i keyfile] [-t|-T] [user@]host [command...]
    ssh-keygen [-f file]

`ssh host` opens a login session; `ssh host command` runs one command and returns its exit status (255 when
the connection or the login failed). Without `user@` the local account name is used. `host` is a name or an
IPv4 address.

| | |
|---|---|
| `-p port` | port of the server (default 22) |
| `-i keyfile` | private key to log in with (default `~/.ssh/id_ed25519`, if it exists) |
| `-t`, `-T` | ask for a terminal on the other side, or do not (default: a terminal exactly when no command is given) |

### Host keys

The first time a host is contacted its key is unknown. The client shows the key's fingerprint and asks:

    The host example.org is not known yet.
    ed25519 key fingerprint: SHA256:...
    Compare it with the fingerprint the host's owner gives you.
    Trust this key and connect? Type yes or no:

Only the full word `yes` continues; the key is then stored in `~/.ssh/known_hosts` (OpenSSH's plain format:
`host ssh-ed25519 AAAA...`, or `[host]:port ...` for another port). From then on the host is accepted without
a question as long as it shows the same key. If it shows a **different** key the client prints a large
warning with the new fingerprint, sends nothing and ends: there is no option to go on. If the change is
expected (the host was set up again), remove its line from `~/.ssh/known_hosts` and connect again.

The first connection to a host has to be made at a terminal: when nobody can be asked (a background job),
an unknown host is refused. `~/.ssh` and `known_hosts` must belong to the user (or root) and not be writable
by anyone else, otherwise the client stops.

### Logging in

1. With a key, if `-i` names one or `~/.ssh/id_ed25519` exists. Create one with `ssh-keygen` and add the line
   it prints (also in `~/.ssh/id_ed25519.pub`) to `~/.ssh/authorized_keys` on the other computer. The private
   key file must belong to the user and have mode 0600, otherwise it is not used. Only ed25519 keys work.
   **Keys protected by a passphrase are not supported**: the client says so and goes on to the password.
   A key file copied from another computer must therefore be one without a passphrase; better make a new key
   here and authorise it there.
2. With the account's password, asked up to three times, if the server allows passwords.

### Sessions

* A login session gets a terminal of the size of the window it runs in (80x24 on the serial console), and
  the other side is told when the window changes. Every key goes to the other side, Ctrl-C included.
  To leave a session that hangs, type Enter, then `~`, then `.`.
* `ssh host command` has no terminal: what is piped in goes to the command, byte for byte, until its end, and
  the output comes back unchanged, so `ssh host cat file > copy` and `cat file | ssh host 'cat > copy'` copy
  single files. There is no `scp` or `sftp` client. Input through a pipe is slow (a few KB/s: the path from
  the shell to an app moves 64 bytes at a time).
* The connection is given new keys every hour or gigabyte, and when the server asks. A server that stays
  silent is asked after a minute whether it is still there; after three unanswered questions the session ends.

### Limits

* One algorithm set, as for the server: the other side needs curve25519-sha256 with strict key exchange,
  an ed25519 host key and chacha20-poly1305 (OpenSSH 9.6 or later with default settings). There is no
  post-quantum key exchange; OpenSSH 10 prints a warning about that when it is the client of the server here.
* IPv4 only. One session per `ssh`. No `~/.ssh/config`, agent, forwarding or jump hosts. Hashed or wildcard
  entries in `known_hosts` are not understood (such a host is asked about as new).
* A login banner of the server is not shown.
