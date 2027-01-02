# KeyApp: the system vault for secrets

KeyApp is the MeoOS counterpart of the macOS Keychain: a system app that keeps passwords, secure notes and
keys/tokens encrypted on the data partition. It also keeps the web passwords of a browser (section 6.5); a general
store for other apps' secrets is planned.

**State of this version:** built and tested in QEMU `virt` as a process of its own (section 8, which also says what
was not tested).

```
 KeyApp GUI (rust/c3apps/src/apps/keyapp.rs)          "keyapp ask" (keyask.rs): web passwords of
        │                                              vendor apps, section 6.5
        ▼                                                      ▼
 keyvault crate (rust/keyvault): file format, key slots, items, password generator
        │  thin FFI (rust/keyvault/src/mono.rs)
        ▼
 Monocypher (sdk/third_party/monocypher): Argon2id, XChaCha20-Poly1305, crypto_wipe, crypto_verify
 ═════ all of the above is /system/apps/keyapp; the window and the question are two processes of it ═════
        │  system calls: files, windows, clipboard, settings, session, getrandom, and its own (section 6.4)
        ▼
 kernel: proc/sys_keyapp.c, lib/keyapp_sys.c (account, login password check, vault folder)
```

No cryptography is invented here: every primitive is Monocypher's (commit cb85237, the 4.x API, already in
the tree). `user/user.mk` builds it into the C library for apps, from which only programs that call it take it, so
it is linked into KeyApp's program and runs in KeyApp's process. The kernel sees ciphertext, plus the typed
login password while it checks it and a copied secret while it is on the clipboard. No Rust crates are added.

## Security summary

What the code does today, checked against the sources named in each point. Later sections give the reasons.

**1. Key derivation.** Argon2id (version 0x13) through Monocypher's `crypto_argon2`: memory 19456 KiB (19 MiB),
2 passes, 1 lane, a 16-byte random salt per key slot (a new one on every re-wrap), 32-byte output, no secret key
and no associated data. The input is the typed password as UTF-8 bytes. The parameters are
`KdfParams::DEFAULT` in `rust/keyvault/src/vault.rs`; they are stored in the slot, and a file asking for
anything outside 8 KiB..256 MiB, 1..16 passes, 1..4 lanes is refused before any work is done. The
implementation is Monocypher, git commit cb85237 (a git snapshot with the 4.x API, not a numbered release),
unmodified, in `sdk/third_party/monocypher/monocypher.c`. No Rust crypto crate, and no external crate at all, was
added: `rust/keyvault/Cargo.toml` has no dependencies, and both `Cargo.lock` files list only `keyvault` and
`c3apps`.

*Memory of a process*: the 19 MiB work area is one block of the process heap. The heap may grow to
`USER_MMAP_BASE`, 256 MB above the start of the program, so the size fits; Argon2 needs a few KB of the 1 MB stack.
Pages appear when they are touched. If the page pool runs low (`PROC_RESERVE_KB`, 4 MB, stays free) the kernel
**ends the process** instead of failing the allocation, so on a machine that is nearly out of memory KeyApp
disappears during an unlock; the vault file is not being written at that moment. `Error::NoMemory` is reported
only when the heap itself cannot grow that far, for example for a file that asks for the full 256 MiB. The work
area is allocated last and is the end of the heap, so freeing it gives the memory back to the system. The
parameters were not lowered for the process model.

**2. Cipher.** XChaCha20-Poly1305 (Monocypher `crypto_aead_lock` / `crypto_aead_unlock`): 32-byte key, 24-byte
nonce, 16-byte tag. Every nonce is 24 fresh bytes from the kernel generator (section 5); there are no counters
and no nonce is derived. Three things are sealed: the master key under the KEK (the key slot), the whole body
under the master key, and inside the body each item's secret and note again, separately, under the master key.
Associated data binds each ciphertext to its place: the slot to the magic, version, vault id and its own type,
KDF parameters and salt; the body to the 32 header bytes (magic, version, slot count, vault id, generation); an
item field to the vault id, item id and field number. **Encrypted**: the item count and, per item, id, kind,
timestamps, owner, title, account, URL, secret and note. **Plaintext on disk**: the magic, format version, slot
count, vault id, generation counter, and per slot its type, KDF parameters, salt, nonce and tag; the body's
nonce, tag and length (padded to a multiple of 256 bytes, so the approximate size of the vault is visible).

**3. Wiping.** All wiping is Monocypher's `crypto_wipe`, mostly through `keyvault::Secret` (wipes its whole
allocation when dropped) and `wipe_string` in keyapp.rs.

| Secret | Wiped when |
|---|---|
| Typed login password | the field's buffer (256 bytes, never reallocated): `Ui::password_wipe` right after each attempt, and on lock; the NUL-terminated copy for the system check and the copy held during the "previous password" prompt: when dropped; the kernel's copy (`proc/sys_keyapp.c`): before the call returns, on every way out (a kill waits until then) |
| KEK, and the 19 MiB Argon2 work area | as soon as the slot has been opened or written |
| Master key, and the plaintext body while it is parsed or serialized | master key: when the vault is dropped, which is what lock is; body: at the end of open/save |
| Item titles, accounts, URLs, owners held by the unlocked vault | on lock, when the item is deleted, and the replaced strings when it is edited |
| Decrypted secrets and notes (they stay ciphertext in memory until needed) | Show: on Hide, after 30 s, on another selection, on lock. Copy: as soon as the secret is on the clipboard; KeyApp keeps nothing of it. Edit form: on Save, Cancel, another selection, lock. The login password is in a password field, a secure note, key or token in a secret editor (`Editor::secret`, 16 KB): one buffer, no undo, deleted bytes zeroed |
| A copied secret on the system clipboard | by the system after 30 s, whatever window has the focus and even if KeyApp has ended (`sys::clipboard_set_secret`); earlier when KeyApp locks or exits (`sys::clipboard_clear_own`, needs no focus, touches only that secret) |

Lock is one function, `App::lock`. It runs for the Lock button and Ctrl+L, **when the screen is locked or the
session ends** (below), after an idle time (no key, no pointer movement in the window) of `keyapp.autolock_min` minutes, on Cancel in a password-change prompt, and after
the window was closed, however that happened. The idle time is **5 minutes** by default (`DEFAULT_AUTOLOCK_MIN` in
keyapp.rs). It is read from the system setting `keyapp.autolock_min` on every frame (at least every half
second): values are clamped to 0..240 minutes and 0 turns the idle lock off.

**Screen lock.** KeyApp remembers the system's lock count (`sys::lock_count`, `C3_session_state`) when a
password is entered and compares it after every wake-up; a different count, or a session that is not active,
runs `App::lock` on an unlocked vault and on a half-typed password. The count cannot be missed, so a lock
followed by an unlock while KeyApp was not running is seen too. `WIN_EV_SESSION` is only what wakes it early
([login-lock.md](../ui/login-lock.md)). The kernel part holds the same line: `C3_keyapp_vault_dir` with `create` = 1,
the step before every save, is refused while the screen is locked and until the password has been verified
again after a lock (`may_write` in `lib/keyapp_sys.c`; an account without a password has nothing to verify).
That stops KeyApp's own saves; the file belongs to the user, so it is not a barrier against other code of that
user.

The setting is changed in KeyApp itself: **Auto-lock...** in the menu of the options button, available only while the vault is unlocked,
offers 1, 5, 15, 30 minutes and Never in the "Lock" panel. The choice is written to the same
system setting, applies on the next frame and is saved by the settings service (section 7). The setting is one
value for the whole system, not per account, and any user can also change it from the shell
(`settings set keyapp.autolock_min 10`); a value that is not one of the five choices is listed in the dropdown as
"10 min". The registry does not validate the key; KeyApp clamps what it reads.

**Not wiped** (known and accepted for now):

* copies the UI makes of item titles, accounts and URLs (list rows, search keys, the detail pane, the delete
  dialog);
* the ordinary text fields: title, account, URL, the one-line Note of a login or key, and the search text. Their
  toolkit field keeps an undo history and reallocates as the text grows; KeyApp wipes only its own last buffer.
  **The one-line Note is encrypted like a secret but typed into such a field**: a real secret belongs into the
  password, the key or a Secure Note;
* typed characters in the display server's event queue, until their slots are reused, and strings the toolkit
  makes to draw a text;
* what another app pasted from the clipboard; and while a secret is on the clipboard, any focused app can read it
  (a sandboxed app only with the Clipboard permission);
* the system password check (`user_check_password`) works on the kernel's copies of the hash state;
* the window's pixels while a secret is shown. A login password is shown read-only; a secure note, and a key or
  token that is new or shown, is readable on screen while it is edited;
* everything in KeyApp's memory, if the process is killed or panics: no destructor runs. User pages are cleared when
  they are allocated (`page_alloc`), not when a process exits, so another process never sees them, but the keys of a
  killed KeyApp stay in unused RAM until the pages are used again. **Planned** by the processes work:
  `PROC_WIPE_ON_EXIT`, a flag that clears a process's pages when it ends. The kernel does not zero its own heap
  blocks when they are freed.

**4. No secure random source.** `getrandom(GRND_NONBLOCK)` fails and nothing falls back to a weaker
generator. No vault can be created (no password field, nothing written). An existing vault opens, because
opening needs no random bytes, and is read-only: Add, Edit and Delete are not shown, Show and Copy work. A
changed login password still opens the vault through the previous-password prompt, and the re-wrap is put off
until a later unlock. The file on disk is not rewritten in any of these cases. Covered by the host tests
`nothing_is_made_without_a_secure_random_source` and `failed_rewrap_changes_nothing`, and by hand in QEMU
(section 5).

**5. File and folder.** `/data/keyapp/<uid>/vault.kv`, written through `vault.tmp` in the same folder. littlefs
has no owners or modes of its own; the VFS keeps uid, gid and mode in a custom attribute and enforces them for
every user except root. `vfs_mkdir` and `vfs_open` take no mode (a new folder is 0755, a new file 0644), so the
modes below are set with `vfs_chmod` right after creation, and every result is checked.

| Path | Owner | Mode | Made by |
|---|---|---|---|
| `/data`, `/data/keyapp` | root | 0711: users can walk through to their own folder, cannot list or create entries. A `/data` that the system made earlier (0755) stays as it is | the system call `C3_keyapp_vault_dir` (`keyapp_vault_dir` in `lib/keyapp_sys.c`), acting as root |
| `/data/keyapp/<uid>` | that user (uid and gid from `/etc/passwd`) | 0700 | the same function |
| `vault.tmp`, then `vault.kv` | that user | 0600, set right after the empty file is created, before any content is written | `write_private` in keyapp.rs, as the user |

`keyapp_vault_dir` is the only privileged step. Only the KeyApp program may call it (section 6.4). It takes the
uid from the calling process, never from an argument,
and creates only what is missing, and only when a vault is saved. It never changes what exists: KeyApp refuses
to open, create or save, with a message that names the path, when `/data` or `/data/keyapp` is not a root-owned
directory closed to group and other for writing, when `/data/keyapp/<uid>` is not a directory owned by that
uid with mode exactly 0700, or when `vault.kv` is not a file of that uid without any group or other bit. The
check runs when KeyApp starts, at every lock, before a password is tried and before every save. The parents
must not be writable by users because whoever can create entries there could prepare another user's folder
and later replace or delete that user's vault.

A new `/data/keyapp/<uid>` gets its mode and owner under the temporary name `<uid>.new` and only then its real
name (`make_user_dir`), so a kill, a fault or a power cut in between never leaves a folder that the check above would
refuse. A kill is also postponed until the folder is made. What can be left is an empty `<uid>.new`, which the next
attempt removes.

**Size limits**: a new secret or note is at most 16 KB (`MAX_SECRET`, the size of the secret editor), a title,
account or URL 1 KB, a login password in the form 256 bytes. A file with secrets up to 64 KB, the limit of format
version 1, is still read; a value that does not fit its field can be shown and copied but is not opened for
editing, so it is never cut short. A vault file larger than 4 MB is not saved, because it could not be read again.

**Atomic write**: the complete new image goes to a newly created `vault.tmp` (an old one is removed first), the
file is closed (littlefs commits on close), then `vfs_rename` replaces `vault.kv` (a littlefs rename is atomic
and power-loss safe). If creating, `vfs_chmod`, writing, closing or renaming fails, `vault.tmp` is removed, the
save is reported as failed and `vault.kv` is untouched. A leftover `vault.tmp` is also removed at start and at
every lock.

Tested through the system call (section 8, cases d and e): root and a second account each create and reopen a
vault; the second account cannot list `/data/keyapp` or read root's vault; a folder with the wrong owner or mode
is refused and left as it is.

**6. Removing a vault with its account.** KeyApp itself never deletes a vault. For account removal there is one
kernel function, `keyapp_vault_remove(uid)` in `lib/keyapp_sys.c`, reached through the hook
`user_secrets_remove(uid)` (section 6.1). What it deletes cannot be recovered, so it is narrow: the caller must
be root; the uid must be 0..65535 and must **not** belong to an existing account (it is called after the
account is gone, so the vault of a live account, root's included, cannot be removed this way); the only path
it builds is `/data/keyapp/<decimal uid>`, which must be a directory (the VFS has no links); the folder may
hold only the regular files `vault.kv` and `vault.tmp`. If anything else is inside, nothing at all is removed
and it returns "directory not empty". Otherwise it removes the two files and then the folder, never
`/data/keyapp` itself or another uid's folder. It does not prompt and does not wait. The removed blocks are not
overwritten on disk: what stays there is ciphertext.

## 1. What it protects against, and what it does not

* **Protects**: the vault file at rest. Whoever copies the disk image, or any app that can read
  `/data/keyapp`, sees only ciphertext: item titles, accounts, URLs, secrets, notes and the number of items
  are all encrypted and authenticated. A modified or truncated file is rejected, never half-read.
* **Protects, on ARM64**: a running KeyApp against other apps. It is a process with its own memory; another app
  cannot read it, whatever its permissions, and a crash of either does not touch the other. On amd64 apps still
  share the kernel's memory and this does not hold.
* **Does not protect**: against the kernel or root; against somebody at the keyboard while the vault is unlocked;
  against an app that the user pastes a secret into. Any program that runs as the same user outside the sandbox
  can read, replace or delete the encrypted file.
* **Not covered**: rollback (replacing the file with an older valid copy) cannot be detected without a
  trusted counter outside the file. A weak login password stays weak: Argon2id only makes each guess
  expensive.
* **Memory hygiene**: keys and decrypted secrets live in buffers that are wiped with `crypto_wipe` when
  dropped; item secrets stay encrypted in memory until they are shown or copied. The exact list, and what is not
  wiped, is in point 3 of the security summary.

## 2. The password is the login password

The vault has no password of its own: it is opened with the **login password of the account that runs
KeyApp**. The password is never stored; a key-encryption key (KEK) is derived from it with Argon2id and a
KeyApp-specific random salt.

* **First run**: KeyApp asks for the login password, checks it with the system (`C3_keyapp_verify`, which calls
  `session_verify`),
  and only then creates the vault, so the two cannot start out different. An account without a password
  cannot have a vault: KeyApp says "set a login password in System Settings first".
* **Unlock**: KeyApp asks for the login password when it is opened locked.
* **Login password changed**: nothing tells KeyApp yet, so it does what macOS does. With `V` = "the typed
  password opens the vault" and `S` = "the system accepts it as the current login password":

  | V | S | Meaning | Action |
  |---|---|---|---|
  | yes | yes | normal | unlock |
  | no | yes | the login password changed | ask for the **previous** password; if it opens the vault, re-wrap the master key with the current one |
  | yes | no | this is the previous password | ask for the **current** password, verify it with the system, re-wrap |
  | no | no | wrong password | error, growing delay from the third failure on |

  The system's check comes first. The count of wrong attempts per account and the wait after each one are
  `session_verify`'s ([login-lock.md](../ui/login-lock.md)), shared with `su` and `passwd`, so closing and reopening
  KeyApp, or running several, gives no extra guesses. While it refuses, KeyApp says how many seconds to wait and
  does not try the vault either. KeyApp counts itself only what the system cannot: a wrong *previous* password
  (and a wrong password for an account that has none now) is delayed by KeyApp, 2, 4, 8, 16, then 30 seconds
  from the third on, and by the cost of Argon2id.

  The vault is never deleted or reset automatically. Re-wrapping writes a complete new file and renames
  it over the old one, so a crash leaves either the old or the new vault, both openable.
* One vault per user: `/data/keyapp/<uid>/vault.kv` (folder mode 0700, file mode 0600, owned by the user). The
  path is built, checked and created in one function, `keyapp_vault_dir` in `lib/keyapp_sys.c` (`vault_dir` in
  keyapp.rs calls it); point 5 of the security summary has the details.

### Why the vault is not in the home folder

Accounts on this base have real homes (`/root`, `/home/<name>`), and the packages design gives every app a
per-user folder `<home>/.appdata/<id>/`. The vault deliberately stays under `/data/keyapp/<uid>/`:

* the sandbox design denies installed apps one fixed prefix, `/data/keyapp` (`SBX_VAULT_PATH`), "whatever was
  granted". A vault under each home would need a second rule per user and would sit inside the tree that
  "access to the home folder" grants cover;
* `.appdata/<id>` belongs to installed packages (the loader creates it, removing the package with `--purge` deletes it).
  KeyApp is a system app, and nothing may ever delete a vault as a side effect;
* a home is what the user browses and cleans up in Files; the vault should not be one careless delete away.

Costs of this choice, accepted for now: a backup of the home folder does not include the vault, and the folder
is named by uid. `userdel` keeps the vault, and `useradd` reuses the lowest free uid, so a new account can
inherit the folder of a removed one. Its password does not open that vault (KeyApp then shows the "your login
password has changed" prompt and changes nothing), but it cannot create its own until an administrator moves
the old folder away (sections 6.1 and 6.6 describe the planned fixes). Removing or archiving
`/data/keyapp/<uid>` belongs to account removal (accounts/login
work); KeyApp itself never does it. Moving the vault later means changing `keyapp_vault_dir` and the sandbox rule
together; the file format does not depend on the path.

## 3. Keys

```
 login password ──Argon2id(salt, 19 MiB, 2 passes, 1 lane)──► KEK (32 bytes)
 KEK ──XChaCha20-Poly1305──► wraps the master key (32 random bytes)      = one "key slot"
 master key ──XChaCha20-Poly1305──► body (all items), and each item's secret and note separately
```

* A random **master key** encrypts the data; the password only wraps it. A password change re-wraps 32
  bytes and never re-keys the items.
* **Key slots**: the header holds 1-4 slots, each (type, KDF parameters, salt, nonce, tag, wrapped master
  key). Type 1 is "typed password, Argon2id", the only one implemented. A later slot type can hold the same
  master key wrapped by a key the login thread derives at sign-in; adding it is not a format break, and
  readers skip slot types they do not know.
* Argon2id defaults: 19456 KiB, 2 passes, 1 lane (the OWASP minimum). The parameters are stored per slot and
  checked on open (8 KiB..256 MiB, 1..16 passes, 1..4 lanes) so a hostile file cannot ask for unbounded work.
* Every encryption uses a fresh random 24-byte nonce. Every ciphertext is bound to its place by associated
  data (a domain label, the vault id, and the slot parameters / header / item id + field), so pieces cannot
  be moved between vaults, items or fields.
* Password comparison is never done on plaintext: "is this the right password" is the Poly1305 tag check
  of the slot (constant time, `crypto_verify16` inside Monocypher).

## 4. File format (version 1, little endian)

```
 header   0  "C3KV"            24  u64 generation (+1 on every save)
          4  u16 version = 1   32  slots, 104 bytes each:
          6  u8  slot count          u8 type, 3 reserved, u32 KiB, u32 passes, u32 lanes,
          7  u8  reserved            salt[16], nonce[24], tag[16], wrapped key[32]
          8  vault id[16]
 body     nonce[24], tag[16], u32 length, ciphertext
 body plaintext: u32 item count, u64 next id, items, zero padding to a multiple of 256 bytes
 item:    u64 id, u8 kind, u64 created, u64 modified, owner, title, account, url   (u32 length + UTF-8)
          sealed secret, sealed note                      (nonce[24], tag[16], u32 length, ciphertext)
```

Associated data: slot = `"C3KV-slot" + header[0..6] + vault id + slot[0..32]`; body =
`"C3KV-body" + header[0..32]`; item field = `"C3KV-item" + vault id + item id + field number`.

Saving: serialize everything, write `vault.tmp`, close it, rename it over `vault.kv` (littlefs renames
atomically and is power-loss safe). A stale `vault.tmp` is deleted at start unless a save is going on. Saves of the
two KeyApp programs are serialized by a kernel lock and start from what is on disk (section 6.5).

## 5. Random numbers

Keys, salts and nonces come from the kernel's cryptographic generator (`lib/random.c`, ChaCha20 seeded from
hardware entropy: virtio-rng or the CPU's RNDR instruction; see docs/network/network.md). KeyApp reaches it through one
function, `secure_random` in keyapp.rs, which calls `c3apps::random::fill` (`getrandom(buf, n,
GRND_NONBLOCK)`). That call never waits and never falls back: with no hardware entropy it returns false, and
every keyvault operation that needs random bytes fails with `Error::Rng` before changing anything.

What KeyApp does when the generator has no entropy (checked when it starts, locks and unlocks):

| Situation | Behaviour |
|---|---|
| No vault yet | No password field, only "No secure random source". Nothing is written. |
| Vault exists | Unlocks normally (opening needs no random bytes) and is **read-only**: a red "Read-only: no secure random source" line; Add, Edit and Delete are not shown, neither as buttons nor in the context menu, and Ctrl+N does nothing; Show and Copy work. |
| Login password changed | The previous-password prompt still opens the vault; the re-wrap is skipped ("Vault still uses the previous password: No secure random source; nothing changed") and is offered again at the next unlock. |

The file on disk is never rewritten in any of these cases. Tested in QEMU without `-device virtio-rng-device`
on `-cpu cortex-a57` (no RNDR); `make BUILD=build-arm64 QEMU_RNG= qemu` gives the same machine.

## 6. Seams with other work

Processes, the sandbox and the login session are in the base. Each place where they plug in is one small
function, in `lib/keyapp_sys.c` (C side) or keyapp.rs (marked `SEAM`).

| Seam | Today | Where |
|---|---|---|
| Secure random (network work, merged in the base) | `random::fill`, fails closed (section 5) | `secure_random` |
| Which account | the uid of the calling process and its name | `C3_keyapp_account`, `account` |
| Verify login password | `session_verify` for that account; a success is noted with the lock count | `C3_keyapp_verify`, `keyapp_verify_password` |
| Lock on screen lock / log out | the lock count and the session state, looked at after every wake-up | `session_locked_since` |
| Vault removed with its account | `user_secrets_remove(uid)`, the strong definition of the hook `user_delete()` calls with `delete_secrets` (`userdel --delete-secrets`) | `user_secrets_remove`, `keyapp_vault_remove`, declared in `include/users.h` |
| Password changed | previous-password prompt (section 2) | `do_unlock`, `do_previous`, `do_current` |
| Vault folder | checked and created with root's rights for the calling process's uid (security summary, point 5) | `C3_keyapp_vault_dir`, `vault_dir` |
| Web passwords of apps | four system calls, caller judged by the kernel (section 6.5) | `keyask::run`, `gui/keyask.c` |

### 6.1 Login work

In use ([login-lock.md](../ui/login-lock.md)):

* **Password check**: `session_verify`. KeyApp reaches it through its own call `C3_keyapp_verify` and not
  through `C3_session_verify`, because the kernel part has to know that the password was shown after the last
  lock (security summary, "Screen lock"). Login passwords are at most `USER_PASSWORD_MAX` (63) bytes.
* **Screen lock and log out**: `C3_session_state` (state and lock count) and `WIN_EV_SESSION`. A process cannot
  subscribe to session events.
* **Accounts**: uids are never reused, so a new account does not meet the vault of a removed one.
  `user_delete(name, true)` calls `user_secrets_remove(uid)`, which removes that account's vault (security
  summary, point 6); without `delete_secrets` the vault stays on disk as an encrypted orphan.

**Planned**:

* **Key handoff at login**: the login screen derives a KeyApp-specific key from the password the user just
  typed and hands it to KeyApp once, so the vault opens without a second prompt. The header already has room:
  that key gets its own key slot (a second slot type wrapping the same master key), which is not a format
  break. The typed-password slot stays as the fallback.
* **Re-wrap on password change** from the keys the kernel derives (`SESSION_EV_PASSWORD`), which needs a way to
  hand them to a process. The previous-password prompt stays for the cases it cannot cover.

### 6.2 Sandbox work

The sandbox is in this base, with grants **per user**: every sandbox call means the user the calling process runs
as (`kernel/sandbox_sys.c`), as KeyApp's own calls do. KeyApp does not use it yet, because no app can ask it for
anything (section 6.5).

Web passwords (section 6.5) do not go through a permission. The rest of this section is for the other apps'
secrets that are still **planned**.

* **Caller identity comes from the kernel only**: `struct proc` carries `app_id[32]` and `is_system`. KeyApp
  never trusts an app id sent inside a request. App ids are `[a-z0-9-]{1,31}`. The vault's owner field holds
  any UTF-8 string up to 1024 bytes (`MAX_FIELD`), so every valid app id fits; the library does not check the
  character set, because the id comes from the kernel.
* **Permission `SBX_KEYCHAIN_OTHERS` = 11** (key `keychain-others`, "Other Apps' Passwords"; the earlier name
  `PERM_KEYCHAIN_OTHERS` is obsolete): off by default. KeyApp does not keep its own grant list; it asks the
  system through two calls for system apps only: `C3_sbx_query` (0x1055, `sandbox::query`
  in Rust) never shows a dialog and answers allowed, denied or not yet asked; `C3_sbx_request_for` (0x1056,
  `sandbox::request_for`) raises the consent prompt for the peer app. Both answer for the user KeyApp runs as.
* **`/data/keyapp/` is closed to every installed app**, whatever it was granted, Full Disk included (tested by
  the sandbox work, not here). Other *system* apps are exempt from the sandbox, so against them encryption is
  the only protection; this is why everything in the file, including titles and the item count, is encrypted.
* **App removal**: when an app is removed its items must go. After unlock KeyApp will purge items whose owner
  is no longer installed (`Vault::purge_owners`), but only if `/data/apps/` was listed successfully, and never
  items the user created (empty owner). A failed or empty listing purges nothing.

### 6.3 Processes work

Built: KeyApp is a program of the system image (`rust/c3apps/src/bin/keyapp.rs`), started by name from the Start menu
or the shell for its window, and by the kernel as `keyapp ask` for a web password (section 6.5). Apps reach it
through system calls, not through sockets: a general secret service for third-party apps, with local sockets and
peer identity, is **planned**.

### 6.4 System calls KeyApp uses

Its own (`sdk/include/keyapp.h`; wrappers in `sdk/user/lib/keyapp.c`). Three are for the vault of the window (handlers in
`proc/sys_keyapp.c`, work in `lib/keyapp_sys.c`) and four for web passwords (`proc/sys_keyask.c`). Their block is 0x10B0-0x10BF in the registry of
[syscall-design.md](../kernel/syscall-design.md).

| Number | Call | Result |
|---|---|---|
| 0x10B0 | `C3_keyapp_account(name, max)` | the account's name; 0 = it has a login password, 2 = it has none |
| 0x10B1 | `C3_keyapp_verify(password, &wait)` | 0 right, 1 wrong, 2 the account has no password, 3 too many wrong attempts, nothing was checked, `wait` = seconds |
| 0x10B2 | `C3_keyapp_vault_dir(dir, max, create)` | the path; 0 ready, 1 no folder yet, 2 a folder is unsafe, 3 `vault.kv` is unsafe |
| 0x10B6 | `C3_keyapp_ask(win, ask, 0)`, `(win, NULL, request)` cancels | the request number; `-EPERM` not allowed or no fresh press, `-EBUSY` another question is open, `-EINVAL` bad origin, account or password. Caller: a vendor package, its own window |
| 0x10B7 | `C3_keyapp_take(win, result)` | after `WIN_EV_KEYAPP` said saved or filled, once; else `-ENOENT`. Caller: the window and process that asked |
| 0x10B8 | `C3_keyapp_agent(op, ...)`: wait for a request, attach the dialog, still pending?, answer | only `keyapp`; only the process the kernel started gets requests |
| 0x10B9 | `C3_keyapp_ctl(op)`: take or release the vault lock, forget the held key | only `keyapp` |

Rules that hold for the first three: the caller must be the program `keyapp` from the read-only system image
(`proc->is_system` and `proc->app_id`, both set by the loader), everyone else gets `-EACCES`, other system apps
included; the account is the uid of the calling process and there is no uid argument; pointers go through
`strncpy_from_user` and `copy_to_user`, so a bad one gives `-EFAULT`; a buffer that is too small gives `-ERANGE`
before anything is done.

What each direct kernel call of the in-kernel version became:

| Used for | Before | Now |
|---|---|---|
| Account and login password | `user_by_uid`, `user_password_state`, `user_check_password`, `current_task->uid` | `C3_keyapp_account`, `C3_keyapp_verify` |
| Vault folder: check, and create as root | `vfs_*` and `user_by_uid` with `current_task->uid` set to 0 | `C3_keyapp_vault_dir` (the same function, now behind the call) |
| Vault file | `vfs_open`, `_read`, `_write`, `_close`, `_stat`, `_remove`, `_rename`, `_chmod` | `openat`, `read`, `write`, `close`, `newfstatat`, `unlinkat`, `renameat`, `fchmodat` through the C library, with the user's own rights (`vfs_chmod` was added to the library) |
| Random bytes | `getrandom` | `getrandom` (278) |
| Clock | `time_now`, `millis`, `task_sleep` | the shared system page and the CPU counter (no call), `nanosleep` |
| Clipboard | `win_clip_set`, `win_clip_get`, `win_clip_size` | `C3_clip_set_secret`, `C3_clip_clear_own`; KeyApp itself no longer reads the clipboard (pasting into a field does) |
| Settings | `setting_get_int`, `setting_set_int` | `C3_setting_get_int`, `C3_setting_set_int` |
| Memory | `kmalloc`, `kfree`, `task_exit` | the process heap (`brk`), `exit_group` |
| Window and drawing | `win_*`, `gfx_*` | `C3_win_*`; drawing is a library in the process |
| Session lock state | `keyapp_session_locked`, always 0 | `C3_session_state` (`session_locked_since` in keyapp.rs) |
| Cryptography | the kernel image's Monocypher | Monocypher linked into the program |
| Vault removal for account deletion | `keyapp_vault_remove`, `user_secrets_remove` | unchanged: kernel code called by account removal, not reachable by a system call |

### 6.5 Web passwords

A browser keeps the passwords of web sites in the vault without ever seeing the vault: it asks for one login to be
saved or filled, and the user answers in a window of KeyApp that the browser does not control
(`sdk/include/keyapp.h`; `proc/sys_keyask.c`, `gui/keyask.c`, `rust/c3apps/src/apps/keyask.rs`).

```mermaid
sequenceDiagram
    participant App as Browser UI process
    participant Sys as Kernel (gui/keyask.c)
    participant Ask as keyapp ask
    participant V as vault.kv
    App->>Sys: C3_keyapp_ask(win, save or fill)
    Sys->>Sys: vendor package? window focused? fresh click or key?
    Sys->>Ask: start it if none is waiting
    Ask->>Sys: C3_keyapp_agent(REQUEST)
    Sys-->>Ask: app name and id, origin, account, password
    Ask->>Sys: C3_keyapp_agent(ATTACH): dialog over the app's window
    Note over Ask: the user types the login password if the vault is locked here, then agrees
    Ask->>V: save: lock, re-read, change, write vault.tmp, rename
    Ask->>Sys: C3_keyapp_agent(ANSWER, result)
    Sys-->>App: WIN_EV_KEYAPP
    App->>Sys: C3_keyapp_take(win): account and password, once
```

**Who may ask**: the main program of an installed package **signed by the vendor** (`pkg_signer_is_vendor`; today
Lara). Refused: helpers (so no web process), restricted and masked processes, programs started outside their
loader, system programs. The kernel judges this from its own process record (`exe` is the package's `app.elf`),
never from anything the program passes; and it must run as the user signed in at the screen. Giving other apps this right later changes only that check.

**What an app gets**: only logins it saved itself. There is no call that lists anything. A web login is an item of
kind Login whose `owner` is `<app id>@vendor`, set from the kernel's record, so a package with the same id from
another signer gets nothing; `url` is the origin, and the title is the host. Items the user typed into KeyApp have
no owner and are never offered, and editing an app's item in KeyApp keeps its owner. KeyApp's window shows the
owner as "Stored by".

**Origin**: `scheme://host[:port]`, `http` or `https`, lower-case ASCII (punycode) or a bracketed IPv6 address,
no default port, no path and no user name. `keyapp_ask_valid` (`lib/keyapp_rules.c`) refuses anything else, and
refuses accounts and passwords that are not UTF-8 or hold control or text-direction characters (255 bytes each).
Matching is exact: no subdomain and no scheme fallback. The browser takes the origin from the committed URL in its
UI process, never from a message of the page, checks it again before filling and cancels the request when the
page is left.

**When it may ask**: the app's window has the focus.

* **Fill** needs a click or key press that has just happened and was not used before (the rule of the Open dialog),
  because it hands a password out.
* **Save** needs one at most 30 s old, used or not: a browser asks only once the site has accepted the sign-in,
  which takes a while, and a save hands nothing back. One press allows one save request.

**The question**: the dialog shows the app's name and id (a package chooses its own name), the whole origin, which
is wrapped and never cut, "Not secure" for `http`, and the account. A save offers Save, Not now and Never (the title
is "Update password?" when the account is saved already, and the account name can be corrected). A fill offers
Fill and Cancel, with a choice of accounts when several are saved and the app named none. It is the system's
trusted window, with the rules of the Open dialog ([sandbox-design.md](sandbox-design.md#a-file-the-user-picks));
in addition its buttons do nothing for the first 0.5 s, Enter confirms only from the login password field, and it
gives up after 110 s. When unlocking leaves nothing to choose (a save of a new account, or one account to fill),
the button press that unlocked is the yes; an update still waits for its own yes under "Update password?". A fill with nothing saved answers "not saved" without a dialog when no password is needed
to know it.

**Results**: saved, filled, not now, never, not saved, failed (the vault cannot be read or written) and cancelled.
"Never" is only reported: the app keeps that list. A lock of the screen, log out, a dialog that is not up within
10 s, the end of `keyapp ask` and the closing of the app's window all end a request without a password. One
request waits at a time, system wide (`-EBUSY`). The kernel holds the password only until the app takes it (or
until the request ends, or 30 s after an answer it did not take) and wipes it.

**How long the vault stays open**: `keyapp ask` keeps the unlocked vault, without a window, for
`ASK_UNLOCKED_MIN` = **5 minutes** after the user's last yes (the one place it is set, in keyask.rs); in that time
a request takes one click. A shorter `keyapp.autolock_min` wins. A cancelled request does not extend it.
The process ends, and the key with it, when
the time is over, and at once on a lock of the screen, log out, a change of the login password, and the Lock
button or Ctrl+L in KeyApp's window. While nothing is held and nothing asked, no process runs. There are no core
dumps.

**Two writers of one vault**: KeyApp's window and `keyapp ask` can run at the same time. Every save in both goes
through `commit` (`keyapp_store.rs`): take the kernel's vault lock, read `vault.kv` again with the key already held
(`Vault::reload`), apply the one change, write `vault.tmp`, rename it, release. When the file no longer opens with
that key, nothing is written. The kernel releases the lock when its holder ends.

**Limits**:

* The system cannot check that a browser really is on the origin it names. "Own items only" is what contains
  that: a lying or compromised app gets at most what it saved itself, and each time the user sees the origin and
  agrees.
* The page's own process gets the password once the browser fills it in.
* The password passes through kernel memory, as the login password does.
* A browser with no vault yet can save: the first save creates it.
* There is no per-app permission: the vendor signature is the gate. `SBX_KEYCHAIN_OTHERS` is not used.
* The planned purge of removed apps' items (section 6.2) must leave web logins alone: removing a browser must not
  delete the user's passwords.

### 6.6 Follow-up: a vault that cannot be opened (planned, not implemented)

Today a vault that nobody can open (forgotten previous password, damaged file, a folder inherited from another
account) blocks creating a new one, because KeyApp never deletes or resets a vault. Planned: after an explicit
confirmation, KeyApp renames the old vault file aside (it is never deleted) and creates a fresh vault.

## 7. The app

The window is 760 x 372 with its title bar and has no menu bar; the sizes below are of content, and the 1 px
line of a part comes after it. Counted from the window's top edge, the frame line being row 0: the line under
the title bar is row 25, the line under the toolbar row 54, the line above the status bar row 350, the status bar
rows 351 to 370 and the bottom frame line row 371.

**Locked and first use** (`prompt_screen`): in the middle of the window, the 64 px icon of KeyApp, a bold line
("KeyApp is locked" or "Create your vault"), and a password field with the placeholder "Login password" and its
button ("Unlock" or "Create") beside it, 240 px together. What went wrong stands 4 px under the field, from its
left edge, in the small face, and the field gets the error border; nothing above moves when it appears. The two screens that follow a changed login password look the same, with
"Previous password" or "Current password", "Update", and a Cancel button. The status bar says "Locked".

**Unlocked.** The window follows the design ([design-system.md](../ui/design-system.md), "KeyApp"), from top to bottom
and left to right:

| Part | Content |
|---|---|
| Toolbar | Add (the default button, also while the form is open), Edit, Delete; at the right the search field, the options button and Lock |
| Category sidebar, `UI_DS_KEYAPP_SIDEBAR_W` | All items, Passwords, Keys, Secure notes |
| Item table, `UI_DS_KEYAPP_LIST_W` | no header; one row of 24 px per item: a key tile and the name, and the account, small and dim, in a column of 112 px; a name is cut only where it would run into that column (72 px of text in a list without a scroll bar), and takes the whole row when the item has no account |
| Detail | a panel titled with the name: User, the secret, Website, Changed (and the owning app, if any), Show/Hide and Copy; a shown login or key also shows its note in a "Note" panel. Or the edit form, or the "Lock" panel |
| Status bar | the number of items (or what the last action did) at the left, "Unlocked" at the right |

The secret's field in the detail is 136 px wide. A shown login password wraps inside it, up to four lines; a
longer one, and a key that does not fit in one line, is shown on lines below the row.

**Menus.** The options button: Auto-lock... ; the menu ends at the button's right edge, and the button is
filled with the accent while it is open. A right click on an item: Edit, Copy secret, Delete.
Keys: Ctrl+N new item, Ctrl+E edit, Ctrl+L lock, Ctrl+W close.

Search matches the name, the account and the URL, inside the chosen category. Kinds (the Type segmented control of
the form): Login, Note, Key. While a new item is being entered no row of the list is selected; Cancel
selects the previous one again. The box of a note or key in the form is 80 px high with 4 px corners. The secret of a login or a key is masked until "Show", in the detail and in the form;
"Generate" fills it without showing it. "Copy" puts the secret on the clipboard as a secret that the system
removes after 30 seconds, or earlier when KeyApp locks or closes. Ctrl+C in the editor of a note or key does the
same. The password generator draws from the secure generator without modulo bias. Delete asks with
`dialog_danger`. The window follows the light/dark theme through the toolkit.

Known differences from the design board (`Apps2Dark--keyapp`, `Apps2Light--keyapp`):

* The board's Access panel and Wi-Fi category are hidden until those features exist.
* The options button and the Show button beside a secret are not on the board.

KeyApp draws one thing itself, because the toolkit has no widget for it: the read-only fields
(`read_only_field`), which take neither the focus nor the pointer. The table is shaped with `Ui::table_view_with`, and
the secret editor gets its round frame from `Editor::radius`; the frame takes the accent color while the editor
has the focus.

A hidden key or token is edited in the same editor, masked (`Editor::set_masked`): it can be typed and pasted
into, and "Show" and "Hide" change only the mask. While it is masked, copy and cut are off ("Copy" in the detail
still copies the stored secret), Ctrl with the arrows goes to the ends of the line, not of words, and the number
of characters and lines can be seen. The editor holds up to 16 KB, the vault's limit for a secret; a paste that
would not fit is refused whole and the status bar says so. Pasting reads the clipboard and leaves it as it was:
the pasted text stays there, as the kind of item it was copied as.

The interface carries no explanations, hints or captions. The only sentences are errors and states: no secure
random source, read-only vault, wrong owner or permissions, login password changed, no login password, save
failed, the wait after wrong passwords, copy failed. In a read-only vault Add, Edit and Delete are not shown.

**Lock panel** (Auto-lock... in the options menu, `autolock_pane` in keyapp.rs): it takes the place of the detail while it is
open and holds one row, "Lock after", with a dropdown (1 min, 5 min, 15 min, 30 min, Never; a value set outside
KeyApp is listed as well), and a Done button. A choice calls
`settings::set_int("keyapp.autolock_min", minutes)` (0 = never); the idle check reads the setting every frame, so
there is nothing to apply or restart, and the settings service writes `/etc/settings.conf` within about 0.3 s. It
needs no random bytes and works while the vault is read-only. Locking closes the panel.

**Timers.** The toolkit runs the closure without input only when asked, so `schedule` (keyapp.rs) asks on every
frame: `request_frame_in` for the end of the time a secret is shown and for the idle lock, and for the password
check, which waits 100 ms so that "Working..." is on screen before Argon2id runs.

For KeyApp the toolkit has `Icon::Key` (the key tile of a row) and `Ui::sidebar_plain`. A login password is
masked while it is typed and read-only while it is shown; a key or token is edited hidden or shown. A secure note is
always edited in the open.

## 8. Tests

**Web passwords** (section 6.5), QEMU with fresh disks and made-up passwords:

| Case | Result |
|---|---|
| `tools/keyapp-web-test.py` on `qemu-virt` and on `qemu-pc`: refused origin, stale press, empty vault, save, update, fill, http beside https, cancel, lock, an item added in KeyApp's window beside a saved one, the same program outside its package | all passed |
| `cargo test` in `rust/keyvault` (own logins only; reload takes over another writer's save) | 22 passed, 1 ignored |
| `make -C tests/host ../../build-hosttests/keyapp_rules_test` (the origin and text rules) | 39 passed |

Not tested: a real PC; two saves at the same moment in QEMU (the lock and the re-read are only covered by the
reload test); log out and a password change while a question is open.

**The current tree** (this branch on `main` 514d262, SenFS as the default file system), QEMU `virt`, fresh
disks; passwords and secrets made up.

| Case | Result |
|---|---|
| Full build, `qemu-virt` | builds, no compiler warnings |
| `cargo test` in `rust/keyvault`; `tools/test-input.sh` | 21 passed, 1 ignored; passed |
| `tests/run.sh 04_gui 05_apps 08_protect 13_settings` | 57 passed, 6 skipped, 1 failed: `test_task_listing_shows_the_flag` does not expect the `UID` column that `/proc/tasks` of the base has |
| `tools/proc-test.py`; `tools/sandbox-qemu-test.py` | all passed |
| `tools/session-test.py` | 101 of 102; "launcher tile starts Editor" fails: the script clicks a fixed point that is not on that tile |
| By hand: create the vault; add a login, a note and a key; lock and reopen; restart and reopen | pass |
| By hand: list names | "Door code" (72 px) is whole beside its account, a name without an account takes the row, a longer one beside an account is cut |
| By hand: delete dialog | inside the window |

Not run again on this tree: amd64; the other cases of the table below.

**The current window on the login session** (an earlier base, the merge of 24 December 2026), QEMU `virt`, a
`TEST=1` image with a 1280 x 800 screen, driven through QMP and the serial shell; all passwords and secrets made
up.

| Case | Result |
|---|---|
| Builds: `qemu-virt` (normal and `TEST=1`), `qemu-pc` | build; no compiler warnings; `qemu-pc` has two linker warnings from Monocypher and the image layout, and was not run |
| `cargo test` in `rust/keyvault`; `tools/test-input.sh` | 21 passed, 1 ignored; passed |
| `tests/run.sh 04_gui 05_apps 08_protect 13_settings` | 51 passed, 6 skipped (they need other build options), 0 failed |
| `tools/proc-test.py`; `tools/sandbox-qemu-test.py` | all passed |
| `tools/session-test.py` | 101 of 102; "launcher tile starts Editor" fails: the script clicks a fixed point that is not on that tile |
| Create the vault; add logins, a note and a key; edit and save an item; delete | pass |
| A key typed and pasted while hidden, then Show | pass |
| Copy, then paste; 33 s later; after Lock; after a screen lock | pasted at once; nothing later, after Lock or after the screen lock |
| Lock and reopen; restart the machine and reopen | pass |
| Screen lock (Leader+L) with an unlocked KeyApp, then sign in again | KeyApp is locked and asks for the password |
| Auto-lock set to 1 min, 75 s without input | locked |
| Login password changed, both rows of the table in section 2 | re-wrapped |
| A second account: own vault, `/data/keyapp` not listable | pass |
| `kill` from that user's `su` shell: KeyApp started by the session, and started from the shell | ended |
| `userdel --delete-secrets` of the second account | its vault folder is gone, root's is unchanged |
| No `virtio-rng-device`: existing vault | read-only: no Add, Edit, Delete; Show and Copy work; `vault.kv` unchanged |
| Lines of the window against the board | rows 0, 25, 54, 350, 371 and columns 129, 362 as on the board, 760 x 372 |

Differences from the board that remain: the frame has the accent color while the window is focused; on the lock
screen after a wrong password the icon, heading and field stay where they were, 11 px lower than the board
draws them; the text in the box of a key starts 4 px lower; a long name of an item that has an account is cut,
since the account column is as wide as the board has it. `design-check.py` does not pass, for these
reasons and because text is drawn differently.

Not tested here: amd64 at run time; a lock of the screen while a password is being checked; the refusal of
`C3_keyapp_vault_dir` after a lock, on its own (KeyApp locks first).

The sections below describe earlier versions; what does not depend on the window or the password check still
applies.

**The menu bar window**, an earlier version, in QEMU `virt` with HVF at 1280 x 800:

| Case | Result |
|---|---|
| Edit: the form of a login opens filled and saves; a generated key | pass |
| Show and Copy; a shown secret hides itself after 30 s without input | pass |
| Auto-lock set to 1 min, then 70 s without input | locked |
| A second start without `virtio-rng-device` | read-only: no Add, Edit or Delete |
| CPU of an idle, unlocked KeyApp (`top`) | 0.0 % |
| `cargo test` in `rust/keyvault`; `tools/proc-test.py`; `tools/sandbox-qemu-test.py`; amd64 build | 21 passed, 1 ignored; all passed; all passed; builds, not run |

**The first window.** The results below are for the version before the window was redrawn: what does not
depend on the window still describes it. QEMU `virt`, driven through QMP (pointer and key events, screen dumps)
and the serial shell. There is no automated GUI test. Cases h and i were run before the last code change of that
version, which touched only the `chello` self-test.

| Case | Result |
|---|---|
| a. `cargo test` in `rust/keyvault` (host): Argon2id (RFC 9106) and XChaCha20-Poly1305 known answers, golden vault image, wrong password, every-byte tamper, truncation, re-wrap, hostile KDF parameters, size limits, generator, failing random source | 21 passed, 1 ignored |
| b. Clean build for `qemu-virt`; build for `qemu-pc` (the in-kernel fallback) | `qemu-virt`: no warnings. `qemu-pc`: builds (two linker warnings, none from KeyApp's files); not run |
| c. `tools/proc-test.py` | all passed |
| d. root and a second account: create, add, edit, delete, reboot, reopen, Show | pass. `/data` and `/data/keyapp` 0711, the account folder 0700, `vault.kv` 0600, each owned as section "File and folder" says |
| d. The second account: list `/data/keyapp`, read root's vault | Permission denied |
| e. KeyApp killed while its folder is being made (a temporary pause in `make_user_dir`) | the kill waits until the folder is made, then ends the process; the folder is the user's, 0700, and the user creates a vault afterwards |
| e. Power cut (QEMU killed) at the same place | `<uid>.new` is left; the next attempt removes it and creates the vault |
| e. An existing account folder with mode 0755, or owned by root | refused with the message naming the folder; nothing changed |
| f. The three system calls from another system program (`chello test`) | `-EACCES` |
| f. From a temporary build that let a test program make the calls: null, unmapped and kernel pointers, short buffers, a 399-byte password, `create` = 2 | `-EFAULT`, `-ERANGE`, `-ENAMETOOLONG`, `-EINVAL`; no crash |
| g. Wrong passwords | from the third on the check waits; also after closing and reopening KeyApp and with two KeyApps at once; another account is not affected; the right password works after the wait |
| g. Login password changed, both rows of the table in section 2 | the vault is re-wrapped and then opens with the new password |
| h. Copy, then another window in front; Lock; Close; `kill` | gone after 30 s with the other window still in front; cleared on lock and close and after a kill |
| i. Idle lock, the edit forms, a paste over 16 KB, layout | pass |
| j. No secure random source, no vault yet | no password field, nothing written |
| j. No secure random source, existing vault | opens read-only: New, Edit, Delete disabled, Show and Copy work; `vault.kv` unchanged |
| j. No secure random source, login password changed | the previous password opens the vault read-only, no re-wrap; `vault.kv` unchanged |
| k. `keyapp_vault_remove` and `user_secrets_remove` through a temporary shell command: not root; bad uid; an existing account; no folder; another file, a subfolder or a folder named `vault.tmp` inside; a file instead of the folder; then the removal | each refused with nothing removed; the last removes `vault.kv`, `vault.tmp` and the folder, and root's vault still opens |
| l. Memory with 2 GB of RAM | free pages drop by about 19 MiB during an unlock and come back after it; after Close the count equals the one before KeyApp started |
| l. The disk images searched for the secrets, notes, titles, accounts, URLs and login passwords used (UTF-8 and UTF-16) | no match |

The temporary pause, the test access to the system calls and the shell command were never committed.

Not tested: the three system calls from an installed app; vault removal called by the `login` branch; amd64 at run
time; closing KeyApp while a clipboard clearing is pending.
