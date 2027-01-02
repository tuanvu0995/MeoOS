# Package repositories

Getting packages from somewhere else than a file the user already has: repositories that a user adds, and later
the built-in repository of the MeoOS publisher. It builds on [packages.md](packages.md).

**Built and tested on ARM64 QEMU:** the list format and the host tool, the kernel's records and the rules below,
the `pkg` repository commands with a repository in a folder or over `https` (through a redirect, with a broken download
continued), the free-space check before a download, the libraries an app needs, and in Software the tabs
**Available** (install, update) and **Repositories** (add, remove). **Not built:** the MeoOS repository, any request
from an app.

**Rules.** MeoOS does not distribute H.264, H.265 or AAC decoders, neither in the system nor from a server of its
own (the project is open source and avoids patent exposure). A package from another repository is an ordinary
third-party app: sandboxed, with the same limits, never treated as signed by MeoOS. A **driver** from another
repository is different: no sandbox holds it, it has all rights of the kernel, and the administrator is told so before
it is installed ([missing-drivers.md](../drivers/missing-drivers.md)).

## What a repository is

A folder on a web server that answers over `https`: a list, its signature, and the package files. Nothing runs on
the server, so GitHub Releases or any static host will do.

    <address>/repo.list          the list
    <address>/repo.list.sig      64 bytes: Ed25519 over "c3os-repository", a zero byte and the SHA-256 of the list
    <address>/<name>.c3pkg       the packages
    <address>/drivers.list       optional, with drivers.list.sig and .kmod files: drivers (missing-drivers.md)

The list is text, one fact per line:

    senos-repo 1
    name Example
    owner Example Developer
    serial 42
    expires 2027-03-01
    key <64 hex digits: the key that signs this list>
    next-key <64 hex digits>                          only while the key is being changed
    signer <64 hex digits>                            a key that signs packages of this repository; up to 4
    package <id> <version> <abi> <arch> <size> <installed size> <sha256> <file name>
    title <name>                                      after an app: its name, at most 31 bytes of printable ASCII,
                                                      never one that reads as the system's
    needs <library id> <abi>                          after a package, one line per dependency, up to 4

* `name` is at most 31 bytes of printable ASCII, as `owner` is at most 63. It may not be `MeoOS` or `Built-in`, nor that of a repository already added (compared
  without regard to case). `owner` is what the publisher says about themselves and is not checked.
* `serial` only grows: the highest accepted is remembered and a lower one refused, so nobody can offer an old list
  with a version that has a known flaw.
* `expires`: after that day the list is not used to install or update. It stops somebody from holding back new
  versions for ever. The host tool sets it (one year unless told otherwise; shorter for the MeoOS repository).
* `abi` is 0 for an app and the ABI number for a library.

**Host tool** (`tools/c3repo.py`, Python only): `c3repo.py build <folder> --key <file> --name <name> --owner
<owner>` reads the headers of the `.c3pkg` files in the folder and writes `repo.list` and its signature with the
next serial. An app's name goes into the list (`title`), so it has to be printable ASCII. The repository's key and the key that signs its packages may be the same file.

## The MeoOS repository

The first repository, built in: its address is a setting with a default, its key is compiled into the system image,
it cannot be removed, and its packages are signed with the vendor's key. It is the only source of shared libraries
(the kernel already refuses a library that is not vendor signed). What is published there first is `webkit`, for the
browser `lara`.

## Adding and removing

With the `pkg` command (`pkg repo`, `pkg repo add <address>`, `pkg repo remove <name>`, `pkg refresh`, `pkg search`,
`pkg install <id>`; the kernel command hands these to the Software app, `rust/software/src/cli.rs`; the address is an `https://` address or a folder of this computer). In Software, the tab **Repositories** shows
name, address and state, with **Add...** and **Remove** (`software --repositories` opens on it). Software does
each request in a thread with `rust/pkgcore`, as the command does; neither parses a list outside the reader below. However the request starts, the approval is given
in the system's dialog on the screen of this computer: there is no way to give it from a shell or over SSH.

Adding fetches the list and shows once: **owner, address, key fingerprint** (the first 128 bits of the SHA-256 of
the key) and "Not checked by MeoOS. Apps run sandboxed." **Add** then asks for an administrator's password in the
system's own dialog (`session_admin_request`, action `repo-add`), also when the caller is root. The dialog shows
the repository's name, "Not checked by MeoOS" and its whole address, and the approval is bound
to the key and the whole address. A change of signers is approved by the repository's name; that approval is good for that
repository alone. Only the kernel writes `/data/repos` (root's, mode 0700): the kernel verifies the list's
signature, takes the grant, and records the address, the key, the signers, the serial and the list. From then on
only that key is accepted: trust on first use.

| State shown | Meaning |
|---|---|
| number of apps | the last list was accepted |
| No answer | the server could not be reached; the last accepted list is kept |
| Invalid signature | the list is not signed by the recorded key; nothing of it is used |
| Key changed | the list names another key that the recorded one did not announce |
| New signers | the list names other package signers, not approved yet |
| Expired | the list is past its date |

**A planned key change** is a list signed with the old key that carries `next-key`: the system records the new key
and expects it from then on. The repository keeps its id and its highest serial through the change, also over a
removal and a new addition, so its apps stay its own. There is no "trust the new key" button: after an unannounced change, installs and
updates from that repository stop until the user removes it and adds it again. **A change of the signers** in a new
list needs an administrator's password again.

**Removing** a repository keeps its apps installed and running; they get no more updates, and its signer keys are
no longer accepted. Adding it again with the same key restores both. The highest serial seen is kept after a
removal, so adding it again does not open the way to an old list.

## Trusting a third party's packages

Today the installer accepts only the keys compiled into the system image
([packages.md, "Signing keys"](packages.md#signing-keys)). Third-party repositories need one more way, kept narrow:

* A package **installed from a repository** may also be signed by a `signer` recorded for that repository, which
  the kernel reads itself from `/data/repos`. Such a key is never the vendor's and never one of `pkg_keys[]`, and
  is accepted for nothing else: not for `pkg install <file>`, not for another repository, not for a library that
  is installed along with the app, not for a system update.
* **Keys are compared whole** (32 bytes), not by the 64-bit fingerprint that `pkg.info` shows today.
* `pkg.info` records the repository as `repo=<id>`, the hash of the key it was added with, which stays when the
  list key changes. The kernel refuses an update of an installed app from any other repository, and `--force` does
  not exist for an install from a repository.
* The existing rule stays: an update must be signed with **the same key** as the installed version. A publisher who
  changes the package key, or moves an app to another repository, has users who must remove it and install it again.
* **MeoOS names win.** A third party's package may not be a shared library, nor use a `meo-` id, a name of the
  system, or an id on the reserved list compiled into the system image (`pkg_id_vendor_only`: `webkit`, `lara`,
  `media-codecs`). The list in the image was chosen over a separately signed one: it is vendor signed as it is, and
  needs no second mechanism; a new reserved id comes with a system update. An app of another repository may depend
  on a MeoOS library, which then comes from the MeoOS repository.
* **Data never passes to another signer.** A plain `pkg remove` keeps the app's data. The system now remembers who
  signed it, and before an id is installed with another signer, sets that data aside for every user and drops its
  grants (`sbx_appdata_retire`, which nothing called until now) and clears its notification switch. KeyApp's items
  are in a vault only KeyApp can open; packages cannot store any yet, and it has to purge them when they can.

### Conditions, and how each is enforced and tested

What is claimed: an installed package is **signed by a signer that the record of its repository trusts**. The
serial, the expiry date and the file's hash are checks of the downloader. Lists are parsed in full only by a
process of their own that has no permissions, files, network or windows and may start nothing
(`software --read`), also when the command runs as root. The kernel installs a file only if it holds the app that was
asked for; the kernel verifies the list's signature and looks up whole lines (`key`,
`next-key`, `signer`, `serial`) in the signed bytes. A list whose date cannot be judged, because the clock is not
set, is refused.

| Condition | Enforced by | Tested by |
|---|---|---|
| adding a repository, and changing its signers, needs an administrator, also for root | the kernel call that writes the record takes the one-time grant of the display server's dialog, bound to the fingerprint | QEMU: without a grant, with another fingerprint's grant, a grant used twice |
| no app can write the records | `/data/repos` is root's, mode 0700, written by the kernel only; a sandboxed app never has the `system` class | QEMU: a sandboxed app with "All files" can neither write nor add |
| a repository key never counts for system updates | updates have their own compiled-in keys and purpose text; the update code does not read `/data/repos` | QEMU: an update signed with a repository's signer is refused |
| never "signed by MeoOS" | `vendor` comes only from `pkg_keys[]` | QEMU: a package of a repository shows third party, one with a restricted permission is refused |
| never a reserved id or a library | the checks of the signer's class, in the installer | host format tests; QEMU |

## Offering, installing and updating

In Software, the tab **Available** lists the apps the added repositories offer, from their last accepted lists:
the app's icon and name, repository, version, size, and **Install**, or **Update** where the installed app came from that
repository and is older. The name of an app that is not installed yet is the one the list gives (`title`), on a
letter tile. Libraries are not listed: they come with the apps that need them. In **Installed**, the **Source**
column says `Built-in` for MeoOS and for an app from a repository its name, cut to 11 characters (`Removed` once
the repository is gone).

A user who is not root presses **Install**, and the system asks for an administrator's password (action
`repo-install`; the window names the app by its display name, with its version, its id and the repository's address, says
"Not checked by MeoOS" and, where a library comes along, "Also installs `<id>`"). The approval is bound to the repository's key and address, the app, its
version and that library, and is good once. The library is MeoOS's own, signed with the vendor's key.

With `pkg`: `search [<text>]`, `install <id> [<repository>]`; `refresh` fetches the lists again. An id offered by two
repositories is installed from the one the user chooses and then stays with it.

**A changed key.** When a repository's list is signed with a key that was neither recorded nor announced,
`pkgcore` installs and updates nothing from it, and its row says **Key changed** with **View...** in place of
Remove: the window shows the old and the new key and offers Remove. There is no way to accept the new key; who
trusts it removes the repository and adds it again.

**New signers.** A list that names other package signers is taken only with an administrator's approval, asked
by `pkg refresh`. Until then the row says **New signers**.

The administrator's window names the repository; to add, install, remove or take new signers it also has a row with the
whole address: the name is the repository's own choice, and two repositories of one server differ only in the path.
Neither that row nor the one in Software's confirmation shortens an address: a long one goes on in further lines. The kernel builds the text of the approval again from what it is
about to do, the repository's name included (`include/session.h`).

## Downloading and installing

The list is parsed and its signature checked by one piece of C with no dependencies (`sdk/lib/repo_list.c`), built
into programs and tested on the host, so that the kernel can use the same code when it keeps the records. The
downloader is a library in user space on [`c3https`](../network/https.md) (`c3apps::https`), used by Software and by the
program behind `pkg`:

1. Fetch the list and its signature; check both, the serial and the date.
2. Check the free space **before** the download: the file and the unpacked package are on the disk at the same
   time, `size + installed size` (about twice the package). If it does not fit, say how much is missing.
3. Download into `<name>.c3pkg.part` with `Client::download(..., resume = true)`. A broken connection keeps what
   arrived; the next try continues it.
4. Stop as soon as more than the listed size arrives. Check size and SHA-256. On a mismatch delete the file and report it; do not resume from it again.
5. Rename to `<id>.c3pkg` and install it with the normal installer. A library that the app needs is downloaded
   into the same folder first, so the installer finds it there ([packages.md](packages.md#installing)).
6. Delete the files, also when the install is refused.

What `c3https` already does: redirects (301, 302, 303, 307, 308; up to 5; never from `https` to `http`), resume
with `Range` (206, 200 and 416 are handled), progress, and stopping from the progress callback. What is missing or
to be checked:

* resume, progress and redirects together have no automatic test ([https.md](../network/https.md#tests));
* `If-Range` with the server's `ETag` has to be added by the caller; the SHA-256 catches a changed file anyway;
* the SHA-256 is computed by reading the finished file again;
* the TCP receive window is 5.8 KB, which limits the speed over long distances: hundreds of megabytes may take
  long. This should be measured before anything is published;
* HTTPS's cryptography backend is marked **experimental**, and HTTPS must not be released with it
  (the release blockers in [https-design.md](../network/https-design.md)). The download depends on that being resolved.

| Case | Behaviour |
|---|---|
| no network, name does not resolve | "no connection"; nothing is changed; the partial file stays |
| clock not set | HTTPS is refused; say that the date has to be set |
| list's signature or serial wrong | refuse the list, use none of it |
| Cancel | stop, delete the partial file |
| power cut or closed window | the partial file stays and is resumed; one older than the list's version is deleted |
| disk fills up | delete the partial file, say how much is missing |

## Hostile lists and packages

| Attack | What stops it |
|---|---|
| somebody on the path, or a taken-over server, changes the list or a file | the list's signature with the recorded key; each file's SHA-256 and its own signature |
| an old list or an old version | the serial and the expiry date; the installer refuses a downgrade |
| a huge or malformed list | at most 256 KiB and 512 packages; a parser that refuses what it does not know; no paths, only file names |
| endless or oversized download | the listed size is the limit; the free-space check before it starts |
| a redirect | followed only to `https` |
| a package posing as part of the system | the reserved ids and names, checked by the kernel |
| a package that wants too much | the sandbox: third party, no restricted permissions, every grant asked from the user; no libraries |
| two repositories, one id | an installed app updates only from its own |

What is not stopped: a repository can offer a harmful app under a harmless name; the sandbox limits what it can
do. A harmful driver is limited by nothing: only the administrator's decision stands before it. The server learns the address of who downloads and what.

## Optional codecs

MeoOS does not host a codec package. The add-on is Debian's own FFmpeg, fetched from Debian: [codecs.md](codecs.md).

## Hosting the MeoOS repository

As read in the providers' documentation on 2026-12-25; check again before choosing.

| | Limits and price |
|---|---|
| GitHub Releases | each file under 2 GiB, up to 1000 per release; no limit on the size of a release or on bandwidth |
| Cloudflare R2 (standard) | 0.0185 USD per GB and month, no charge for downloads; free each month: 10 GB stored, 1 million class A and 10 million class B operations |
| A server of our own | money every month and somebody to keep it |

**Decided on 2026-12-28: Cloudflare R2 at `https://meoos-repo.pixalab.co`**, for packages and drivers, signed with the
vendor's key. It is not set up yet. A release build is given the address with `DRIVER_REPO` ([build.md](../development/build.md)). The
address is fixed in every release, so it has to keep working for machines that were not updated.

## Patents and licences

This is not legal advice.

* Whoever hosts a decoder distributes it, also when installing it is optional. Source licences (open source
  included) do not cover patents. Hence the rule at the top of this page.
* Every package that is published has its licences checked, and the source offered where they ask for it (FFmpeg
  and GStreamer are LGPL or GPL).
* What a third party hosts is that party's responsibility; MeoOS shows that it did not check it.

## Tests

    make BUILD=build-arm64 pkg-test                                  # host: the list format, the tool, damaged lists
    make BUILD=build-arm64 pkg APP=hello-pkg && make -C senfs tool
    python3 tools/c3pkg/repo_qemu_test.py build-arm64                # QEMU: the dialog, installs, every refusal

    python3 tools/c3pkg/repo_https_test.py build-arm64               # QEMU against an https server on this computer
    python3 tools/c3pkg/software_repo_test.py build-arm64            # QEMU: the tabs, by clicks, as an ordinary user

Not covered by a test: an update that is signed with a repository's key (no code reads `/data/repos` there), a
sandboxed app trying to write a record.

**Before apps get a read API to KeyApp:** its entries have to be split by signer as app data is, or an app of
another signer under the same id would read them.

## Open

1. The kernel accepting keys that are not in the system image (narrowly, as above): a change of what
   [packages.md](packages.md) promises today.
2. Where to host the MeoOS repository; the release signing key: who holds it, where it is kept, how it is replaced.
3. HTTPS is marked experimental and must not be released as it is (the release blockers in [https-design.md](../network/https-design.md)).
4. The codec add-on ([codecs.md](codecs.md)).
