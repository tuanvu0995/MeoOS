# Bluetooth

Bluetooth Low Energy keyboards and mice: the host stack in `lib/bt/`, a driver for USB adapters, a service that
keeps the paired devices, the Bluetooth control on the top bar, the Bluetooth page of System Settings and the `bt`
command.

**State:** the stack is tested against a simulated adapter and a fake USB core; the bar and the page in QEMU with
the scenes of the design boards (`DESIGN_SAMPLE`). On the PC's Apple adapter (`05ac:828f`) the adapter starts
from its ROM and scans. Pairing, reconnecting and input with a real keyboard or mouse: **not yet tried**.
Bluetooth Classic (headphones, phones, older keyboards) is **Planned**.

## Parts

```mermaid
flowchart TB
    cmd["bt command"] --> svc["kernel/bluetooth.c: the service task, paired devices, firmware file"]
    bar["gui/bt_gui.c: the bar's control"] -- "bt_service.h" --> svc
    prefs["System Settings > Bluetooth"] -- "C3_bt_status, C3_bt_request" --> svc
    svc -- "bt.h: requests" --> gap
    gap -- "bt.h: events" --> svc
    svc --> input["drivers/hidinput.c: input events"]
    subgraph host["lib/bt/"]
        gap["gap.c: scan, connect, bonds"]
        smp["smp.c: pairing"]
        gatt["gatt.c: HID over GATT"]
        map["lib/hidmap.c: report descriptors"]
        l2cap["l2cap.c: ATT, SMP, signalling channels"]
        hci["hci.c: commands, events, ACL data"]
        crypto["crypto.c: CMAC, pairing functions (AES in lib/aes.c)"]
        bcm["bcm.c: Broadcom patch download"]
        gap --> smp --> crypto
        gap --> gatt --> map
        l2cap --> smp
        l2cap --> gatt
        hci --> l2cap
        hci --> gap
        hci -- "struct bt_vendor" --> bcm
    end
    hci -- "send()" --> usb["drivers/usb/usb_bt.c"]
    usb -- "bluetooth.h: queued packets" --> svc
```

| File | What it is |
|---|---|
| `include/bt.h` | the interface for the manager: requests, events, bonds, input reports |
| `include/bt_hci.h` | the interface for drivers: transport and vendor setup |
| `include/bluetooth.h` | how a driver adds its adapter to the service |
| `include/bt_bcm.h`, `lib/bt/bcm.c` | the Broadcom vendor setup |
| `kernel/bluetooth.c` | the service task, the saved devices and the `bt` command |
| `sdk/include/bt_service.h` | the service as the bar, System Settings and the `bt` command see it |
| `sdk/user/lib/bt.c`, `sdk/rust/meokit/src/bt.rs` | the two system calls, for System Settings only |
| `gui/bt_gui.c` | the Bluetooth cell of the top bar and its popup |
| `rust/c3apps/src/apps/prefs/bluetooth.rs` | the Bluetooth page of System Settings |
| `drivers/usb/usb_bt.c` | USB adapters: a USB class driver, and a [module](driver-modules.md) with `MODULES=1` |
| `lib/bt/bt_int.h` | state and internal calls, with every limit |
| `tests/host/bt_sim.c` | a simulated controller with a keyboard and a mouse |
| `tests/host/bt_test.c`, `bt_crypto_test.c`, `usb_bt_test.c` | the tests |
| `tools/bt-ui-shots.py` | screenshots of the bar and the page beside the design boards |

The stack has no tasks, locks, timers or allocation. The service calls `bt_host_rx()` for every packet,
`bt_host_tick()` and the request functions, all under one lock. A driver's `bluetooth_rx()` only
queues, so it may be called with the driver's locks held.

The service task does not poll. It sleeps until a packet, a request of the `bt` command, or an adapter that
is added or removed wakes it, or until the next protocol timeout that `bt_host_wait_ms()` reports (command,
pairing, GATT discovery, connection, a vendor command's delay). With no timeout running it sleeps without one.
The stack's clock moves only at `bt_host_tick()`, so the service ticks before packets and requests, and wakes
the task after a request. A USB controller without an interrupt is still polled by the USB task
([`usb.c`](../../drivers/usb/usb.c)): at least every 16 ms while an adapter is switched on.

## Adding a driver

A transport fills `struct hci_transport_ops.send()`, calls `bluetooth_add()` and hands every received event and
ACL packet to `bluetooth_rx()`. A chip that needs a firmware patch also gets a `struct bt_vendor`, chosen by
vendor and product id, which hands the stack one command at a time (with a delay if it needs one) before
start-up continues. One adapter at a time.

### USB

`usb_bt.c` takes a USB interface of class e0/01/01. Broadcom adapters and Apple cards with a Broadcom chip use
the vendor class ff/01/01 instead, which is taken from vendors `0a5c` and `05ac` only. Apple cards such as
`05ac:828f` (in the PC) start from their ROM; a patch is loaded for them too when its file exists (below). Events arrive
on the interrupt endpoint and data on the bulk endpoints, one transfer of one maximum packet at a time, put
together by the length in the packet's own header. A stalled endpoint is cleared by the usb task, at most 5
times in a row. Without a USB interrupt the adapter is polled every 16 ms, so a long packet takes several polls
(a faster rate for a connected mouse is Planned). The voice endpoints are not used.

The controller of a MacBook (`05ac:8290`, a BCM20703A1) uses e0/01/01 in a composite device (class ef) that
also shows a HID keyboard and mouse: Apple's "HID proxy" mode, which the firmware uses before a system takes
over. Those interfaces are left alone (`usb_is_bt_hci()` in `drivers/usb/usb.h`, `bt_proxy` in
`struct usb_iface`), and the log names them: `[usb] port 2: interface 1, HID keyboard of the Bluetooth
controller (HID proxy, for the firmware): not used`.

### Broadcom firmware

The patch is the vendor's file and is **never part of the source tree or an image**. It is looked for in
`/data/firmware/brcm/` under the names Linux uses (`linux-firmware`, `brcm/`): `<chip>-<vendor>-<product>.hcd`,
e.g. `BCM20703A1-05ac-8290.hcd`, else `BCM-<vendor>-<product>.hcd`; then in the older place
`/data/firmware/bluetooth/<vendor>-<product>.hcd` (hex ids, e.g. `0a5c-21e8.hcd`). It is loaded into the
controller's RAM at every start. The user adds the file in Software, Drivers ([firmware.md](firmware.md)). Without it the controller runs what is in its ROM, which may be enough, and
the log says `[bt] 05ac:8290: no patch in /data/firmware/brcm (<chip>-05ac-8290.hcd): the adapter runs what is in
its ROM`. A Windows driver ships the same patch in another format, which has to be converted first. Take the file only
from a copy of the vendor's software that you are licensed to use, and do not pass it on.

The setup (`lib/bt/bcm.c`, as Linux's `btbcm.c`) reads Read Local Version before the patch and again after it,
and Read Local Name at the end. The chip is named from the LMP subversion (`bt_bcm_chip()`, Linux's table), and
the log says what the adapter is when it is ready, e.g.
`[bt] 05ac:8290 BCM20703A1, HCI 6.4096, subversion 2105, name "...", ready` (", patched" when a patch was sent).

A patch is made of two commands only, write RAM (`0xFC4C`) and launch RAM (`0xFC4E`). A file that holds any
other command, or that does not parse to its end, is not sent at all.

## The service

The task starts when a driver adds an adapter. It waits for `/data` (at most 30 s at boot) and reads
`/data/system/bluetooth` (mode 0600, root's): whether Bluetooth is on, and per paired device its keys, its name
and what it is. The file is written again (to `bluetooth.new`, then renamed) when a device is paired or
forgotten and when Bluetooth is switched; keys in memory are wiped when they are dropped. Bluetooth is off until
it is switched on once; while it is off nothing is sent to the adapter (it gets an HCI reset).

While it is on, every paired device that the user has not disconnected is given to the stack, which connects
it again whenever it advertises. A paired device is Not connected, Connecting (waited for), Connected, or Not
reachable (no connection within 15 s of being asked for; it is still waited for). Disconnect stops waiting
until Connect. A scan for devices to pair lasts 4 s and is asked again while the page shows them, so nothing
scans when no one looks; up to 8 devices nearby are kept, with what their advertising says they are
(appearance: keyboard, mouse, audio, phone).

The bar, System Settings and the `bt` command see the same state (`sdk/include/bt_service.h`). Its version number
moves at every change, so the bar redraws only then. The two system calls `C3_bt_status` and `C3_bt_request`
answer only System Settings (a system app named `prefs`); other programs get `EPERM`.

## Using it

The bar shows a Bluetooth cell left of the speaker on a machine with an adapter: the rune, with a dot at each
side while a device is connected, struck through while Bluetooth is off. Its popup (272 wide, its right edge
on the cell's) has the switch, the paired devices (tile in the accent while connected, a tick at the right;
under the pointer "Disconnect" or "Connect"; "Connecting..." with a stop cross; "Not reachable" in red; a click
connects or disconnects) and "Bluetooth settings...". System Settings > Bluetooth (teal, after Network; hidden
without an adapter) has the switch and the computer's name, the paired devices with Connect or Disconnect,
the devices nearby with Pair, and Forget device for the chosen row. A keyboard's passkey shows in a window of
its own, "Pair with <name>", with Cancel.

As root: `bt` (state and paired devices), `bt on`, `bt off`, `bt scan` (lists what advertises for 10 seconds),
`bt connect <number>` (pairs a device of the scan; for a keyboard it prints the passkey to type), `bt disconnect
<n>`, `bt reconnect <n>`, `bt forget <n>` (a paired device by its number in `bt`). The device must be in pairing
mode to be paired.

## A connection

```mermaid
stateDiagram-v2
    [*] --> Connecting: bt_connect(), or a bonded device advertises
    Connecting --> Securing: connection complete
    Securing --> Discovering: paired, or encrypted with the bond
    Discovering --> Ready: input reports subscribed
    Ready --> [*]: disconnected
    Securing --> Closing: pairing or encryption failed
    Discovering --> Closing: no HID service
    Closing --> [*]
    Connecting --> [*]: timeout (10 s)
```

Up to 4 devices are connected at once, and one of them is being set up at any moment. While a bonded device is
missing, the host scans and reconnects it when it advertises.

## Pairing and security

* **LE Secure Connections** where both sides support it; the controller does the elliptic-curve work. Older
  controllers and devices use **LE legacy pairing**, which someone listening during pairing can break.
* A keyboard gets a passkey to type. A mouse pairs "just works", which does not protect against an attacker in
  the middle during pairing. A device that claims to have neither keyboard nor display gets "just works" too,
  whatever it is.
* **Keys are accepted only from a device paired with a passkey** (MITM protection, kept in the bond as
  `BT_BOND_MITM`), because they count as the machine's own keyboard, also at system and installer prompts.
  Every keyboard report of a "just works" device is dropped, on first pairing and after reconnecting; it can
  still move the pointer and click. A keyboard that can only pair that way does not work.
* Encryption keys shorter than 128 bits are refused.
* A bonded address that cannot encrypt with the stored key is disconnected, never paired again by itself.
* Input is accepted only on an encrypted link.
* Bonds hold secret keys. The service stores them readable by root only.
* The AES code uses a table, so it is not constant-time.

## Limits

8 bonds, 4 connections, 1 adapter; report maps up to 512 bytes, 8 report characteristics, 16 fields. The
default ATT MTU is used. Keyboard LEDs (output reports), battery level, Bluetooth Classic (most headphones,
some older keyboards and mice) and audio are not implemented.

## Tests

    make -C tests/host OUT=/tmp/bt /tmp/bt/bt_crypto_test /tmp/bt/bt_test /tmp/bt/usb_bt_test

Run the three programs it builds. The bar and the page, with an image made with `DESIGN_SAMPLE=1` (its `bt sample
<n>` shows the scenes of the boards):

    python3 tools/bt-ui-shots.py --design <boards> --out <dir> <build>

`bt_crypto_test` checks the cryptography against published vectors (FIPS 197, RFC 4493, the Core
Specification's sample data). `bt_test` runs pairing (both kinds, with and without a passkey), reconnection,
two devices at once, the refusals above, the Broadcom download and random input, under AddressSanitizer and UBSan. The simulator and
the stack share the pairing functions and were written together, so the tests show that the two agree, not that
a real device will. `usb_bt_test` runs the USB driver against a fake USB core.
