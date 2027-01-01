# Firmware the user adds

**State: written. Seen working in QEMU with a stand-in driver (`tools/firmware-test.py`); the MacBook's Wi-Fi and
Bluetooth use the same loader but have not been tried with it on the machine.**

Some chips need a program of their own, loaded by the driver at every start. MeoOS does not ship the ones it may not or
does not want to ship (the MacBook's Wi-Fi, Bluetooth and camera files). The user downloads the file and adds it, on the
same page for every driver.

## For the user

1. Software, tab Drivers. The device's row says **Needs firmware**, and the line below names the file.
2. Download the file, or copy it to a FAT32 USB stick and open the stick in Files.
3. Press **Add file** in that row and double-click the file.
4. Type an administrator's password.
5. Restart.

From a terminal:

```sh
pkg firmware                                    # what drivers asked for, and what was added
pkg firmware install ~/Downloads/x.bin          # the name is the one a driver asked for
pkg firmware install x.bin brcm/x.bin           # or say it: as root only, for a file nothing asked for
pkg firmware remove brcm/x.bin                  # root
```

A driver can be added from a file the same way (Add file at the top of the tab, a `.kmod`), so a machine without a
network can get its network driver: [missing-drivers.md](missing-drivers.md#installing-from-a-file).

A wrong file that a driver has already read is replaced with **Add file** at the top of the tab, picking a file with
exactly the wanted name; it asks for the password again.

## How it works

```mermaid
sequenceDiagram
    participant D as Driver (start)
    participant F as kernel/firmware.c
    participant S as Software / pkg
    participant A as Administrator dialog (gui/admin.c)
    D->>F: firmware_load("brcm/x.bin", who)
    F-->>D: not there, noted as missing
    S->>F: reads /proc/firmware
    S->>S: the user picks a file
    S->>A: consent "firmware-install", "sha256:H brcm/x.bin"
    A-->>S: approved, good once
    S->>F: C3_firmware_install(path, name)
    F->>F: copies the file, checks the consent against the copy
    F->>F: writes /data/firmware/brcm/x.bin (root, 0644)
    Note over D,F: next start
    D->>F: firmware_load("brcm/x.bin", who)
    F-->>D: the file's bytes
```

## For a driver

`include/firmware.h`. Ask for a file by the name Linux uses under `linux-firmware`, so that people find it:

```c
static const struct firmware_request fw = { "bwfm", "Wi-Fi card", "brcm/brcmfmac43602-pcie.bin", false };
void *data = NULL;
size_t size = 0;
int e = firmware_load(&fw, &data, &size, FIRMWARE_MAX_FILE);   /* kmalloc'd on success */
```

- `driver` is the name in `/proc/hardware`, which is how Software puts the request on the right row.
- `optional` is for a file the device works without; no row asks for it.
- A driver module may call it (it is exported, `kernel/module_exports.c`).
- A file is taken only if it is root's and nobody else may write it.

`/proc/firmware` has one line per file asked for since the start: `<state> <driver> <name> <device>`, the state one of
`missing`, `optional`, `loaded`, `added` (installed since, used after a restart). It is closed to confined processes.

## Calls

| Call | Who | What |
|---|---|---|
| `C3_firmware_install(path, name, why, max)` (0x10BA) | system apps, not confined | copies `path` into `/data/firmware/<name>` |
| `C3_firmware_remove(name)` (0x10BB) | root | deletes it |

A name is at most three parts of letters, digits and `. , _ + -`, none starting with a dot (`lib/firmware_name.c`).
A file is at most 8 MiB.

## Security

The kernel hands firmware to hardware that can usually reach all of memory, and MeoOS does not check what is in it.

- Only an administrator installs a file. The consent names the file and its SHA-256, is good once, and is checked
  against the kernel's own copy, so the file cannot be swapped after the question.
- Without root, only a name that a driver asked for in this start is accepted, and no more bytes than it takes.
- The dialog shows the file's name, the device, and "Not checked by MeoOS".
- The kernel writes the file as root (the caller may not write there), and `firmware_load` refuses a file that is not
  root's or that others may write.
- Confined and self-restricted processes are refused, whatever consent they hold.

## Files

| File | What |
|---|---|
| `include/firmware.h`, `kernel/firmware.c` | load, save, delete, the list of requests |
| `lib/firmware_name.c` | which names are allowed (`tests/host/firmware_name_test.c`) |
| `proc/sys_firmware.c`, `user/lib/firmware.c`, `fs/proc.c` | the calls and `/proc/firmware` |
| `gui/admin.c` | the question `firmware-install` |
| `rust/pkgcore/src/firmware.rs`, `rust/software/src/drivers.rs`, `cli.rs` | matching, the tab, `pkg firmware` |

## Limits

- A file is read at the next start; nothing reloads a running driver.
- A driver asks only when it starts and finds its device, so there is no request before that.
- A Bluetooth adapter may work from its ROM without the patch; its row still says Needs firmware.
- The file chooser has no field to type a path; the file has to be in a folder it can be browsed to.
