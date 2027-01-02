# Sharing folders on the local network

A folder of your own can be opened from other computers and phones on the same network: in a web browser, or
as a network folder over WebDAV (macOS Finder, "Connect to Server"). Off until you share something.

> **The contents are not encrypted.** Somebody who can listen on the network can read the files, and can try
> to guess a weak password without being noticed. Somebody who can get between the two computers can change
> what is transferred, and a server that pretends to be this one can ask for the password in the clear (Basic
> authentication) and get it. Share on networks you trust, and use **Generate** for the password.

## Using it

- **Files**: right-click a folder, **Share...**, choose *Read only* (the default) or *Read and write*, set a
  password of 8 characters or more. The dialog then shows the address, for example
  `http://<this-computer>/Pictures`, its QR code and the user name (your account name).
- **System Settings, Sharing**: the one list of everything shared. The switch turns all of it off and keeps the
  list; each folder's access and password; **Stop sharing**; who used it lately ("Recent visitors": there is
  no session to disconnect, so change the password to shut somebody out).
- **Top bar**: while folders are served, a cell shows the share sign; its menu lists them, stops all of it and
  opens the settings.
- **On the other device**: open the address in a browser and sign in with the account name and the folder's
  password. A read-and-write folder has an **Upload** button. In Finder: *Go, Connect to Server*, the same
  address. Explorer and phones are expected to use the browser (their WebDAV clients were not tested).

## What is shared, and what is not

| Rule | Where it is held |
|---|---|
| only folders that belong to the sharing account and lie below its home: not the home itself, no system folder, nothing with a hidden name on the way, no link | `check_folder()`, `net/share.c`, and the kernel (below) |
| no share inside another one, so one folder's password never reaches another's files | `overlaps()`, `net/share.c`, and the kernel |
| hidden files and links inside a shared folder are not listed, read or written | the server, and the kernel (below) |
| the folders of one account at a time | `net/share.c` |
| 8 folders; paths of at most 127 bytes (a longer one answers 414) | `sdk/include/share.h`, the system's path limit |
| only the local subnet: the server drops others, and the firewall opens the port for the local network | `rust/c3apps/src/share/mod.rs`, `fw_service_open()` |
| Digest authentication only; a repeated request is refused; after 5 wrong passwords an address waits, up to a minute | `rust/c3apps/src/share/digest.rs` |

The password itself is not stored: `/etc/shares` (root only) holds `MD5(user:realm:password)`, which is what
Digest authentication needs, and which is as good as the password to whoever reads it. MD5 is used because it
is what the clients speak.

A shared folder that is deleted, renamed, moved or given to another account is taken off the list when the server
next starts (at boot and after every change to the list); the other folders stay shared. Until then its address
answers 404 or 403.

macOS writes a `._name` file beside every file and a `.DS_Store` in folders. They are accepted and thrown
away, as hidden names are not shared.

## How it is built

```mermaid
flowchart LR
    U["Files, System Settings"] -- "c3_share_put / remove / enable" --> K["net/share.c<br/>/etc/shares"]
    B["top bar<br/>gui/compositor.c"] -- "share_snapshot()" --> K
    K -- "svc_request(): service 'sharing'" --> I["init"]
    I -- starts --> S["sharesrv"]
    S -- "c3_share_config, then C3_sbx_confine" --> K
    O["another device"] -- "HTTP, WebDAV :80" --> S
```

```mermaid
sequenceDiagram
    participant S as sharesrv (root)
    participant K as kernel
    S->>K: c3_share_config(): account, folders, hashes
    S->>K: socket, bind :80 (or :8080), listen
    S->>K: C3_sbx_confine(): the account, the folders
    Note over S,K: from here: that account, those folders, no new sockets
    S->>K: c3_share_ready(port): the firewall opens it
    S->>S: one poll() loop, at most 4 connections
    S->>K: c3_share_visit(address, folder)
```

- **The server** is the program `sharesrv` (`rust/c3apps/src/bin/sharesrv.rs`, modules in
  `rust/c3apps/src/share/`), a built-in [service](../system/services.md) named `sharing`, `user = root` until it confines
  itself. Every change to the list restarts it. Its port is 80, or 8080 when the web server has 80 (it waits a second for 80 first: after a restart the port comes free a moment late); the address
  shown says which.
- **Confinement**: before it reads a byte from the network it gives up everything but its sockets and the
  shared folders ([sandbox-design.md](../security/sandbox-design.md#the-server-level)). A fault in its parsing reaches
  those folders, with that account's rights, and nothing else.
- **HTTP**: `GET`, `HEAD` (one range), `PUT` (with `Content-Length` or chunked), `DELETE`, `OPTIONS`, and of
  WebDAV `PROPFIND` (depth 0 and 1), `PROPPATCH`, `MKCOL`, `COPY`, `MOVE`, `LOCK`, `UNLOCK`. Files go through
  16 KB buffers. An upload is written to `name~N.part` beside its target and renamed when complete.
- A folder page or `PROPFIND` shows at most 2000 entries.

## Limits and what is not there

- Locks are granted and not enforced: two clients writing one file at once are not kept apart.
- `PROPPATCH` answers success and keeps nothing.
- A `COPY` or a recursive `DELETE` of a large folder holds the other connections up until it is done.
- **Planned**: HTTPS, downloading a folder as a zip file, opening other computers' folders from Files, names by
  mDNS, sending a file to a nearby device.

## Tests

`tools/test-share.sh` (on the development computer: the protocol code, Digest, MD5, the QR encoder),
`tests/host/restrict_test.c` (the calls a confined process has), `tests/cases/41_sharing.py` (in QEMU: the
confinement from inside, the dialogs, the server from outside).
