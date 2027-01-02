# USB

MeoOS has a small USB host stack: an xHCI controller driver, device enumeration on the root ports and
behind hubs, keyboards and mice (HID boot protocol) and mass storage (USB sticks and disks). Its purpose is
to run MeoOS from a USB stick on a UEFI PC without installing anything, with a USB keyboard and mouse, and
to leave the kernel log on that stick. It is developed and tested in QEMU; on real hardware it has run
on one PC only (see "On a real PC" and "Not tested").

    make SOC=qemu-virt BUILD=build-arm64 qemu-usb              # GUI; keyboard, mouse and system disk are USB
    make SOC=qemu-virt BUILD=build-arm64 qemu-usb-nographic    # shell on the terminal only
    make SOC=qemu-virt BUILD=build-arm64 usb-stick             # boot-stick shaped image (GPT), see below
    make SOC=qemu-virt BUILD=build-arm64 qemu-usb USB_DISK=build-arm64/usb-stick.img

    tools/usb-test.py build-arm64                              # the automated checks, see "Tested"

Shell commands: `lsusb` lists the devices, `lspci` shows the controller.

## Files

| File | What it is |
|---|---|
| `drivers/usb/usb.h` | every interface of the stack, with the locking rules |
| `drivers/usb/xhci.c` | the xHCI driver: controller start, ports, device slots, control/bulk/interrupt transfers |
| `drivers/usb/xhci_pci.c` | finds xHCI controllers on PCI (class 0c.03.30); the only file that knows the bus |
| `drivers/usb/usb.c` | the lock, the device tree, enumeration, class driver binding, hot plug, the `usb` task, `lsusb` |
| `drivers/usb/usb_hub.c` | hubs: descriptor, port power, port status and reset, status change endpoint |
| `drivers/usb/usb_hid.c` | boot keyboard and mouse; their reports become input events in `drivers/hidinput.c`, shared with Bluetooth. A [module](driver-modules.md) with `MODULES=1` |
| `drivers/usb/usb_hid_mouse.c` | for `usb_hid.c`: reads a mouse's report descriptor (`lib/hidmap.c`) and its reports in report protocol, see "Keyboard and mouse". No hardware access |
| `drivers/usb/usb_hid_apple.c` | the MacBook Pro 2015 keyboard and trackpad (`05ac:0272`-`0274`, Linux's "wellspring 9") for `usb_hid.c`: the keyboard in report protocol for its Fn key (F1/F2 brightness, F7-F9 media, F10-F12 sound, Fn+F-key the plain key; `keyboard.fn_keys` = 1 turns the F-keys round, so that they are plain without Fn), the trackpad in its multitouch mode ([pointer.md](../ui/pointer.md#trackpads): movement, scrolling, clicks, taps, three-finger swipes). Either falls back to boot protocol and says why in the log (`[apple-kbd]`, `[bcm5974]`) |
| `drivers/usb/usb_bt.c` | Bluetooth adapters: HCI transport for the service in [bluetooth.md](bluetooth.md). A [module](driver-modules.md) with `MODULES=1` |
| `drivers/usb/usb_mt7601u*.c` | MT7601U Wi-Fi adapters (`148f:7601`), host-managed, for the service in [wifi.md](wifi.md). A [module](driver-modules.md) with `MODULES=1` |
| `drivers/usb/usb_cdc_ecm*.c` | USB Ethernet adapters of the CDC Ethernet class (ECM), see [USB Ethernet](#usb-ethernet-cdc-ecm). A [module](driver-modules.md) with `MODULES=1` |
| `drivers/usb/usb_msc.c` | mass storage: bulk-only transport and SCSI; the root view (a `struct blockdev`), its write protection, the log extent |
| `drivers/usb/usb_root.c` | picks the disk and partition the system lives on (GPT, boot disk GUID) |
| `drivers/usb/usb_log.c` | the kernel log file on the boot stick: read-only FAT32 lookup, then sector writes inside the file |
| `soc/qemu-virt/pci_host.c` | ARM64 QEMU: the PCIe host from the device tree (`include/pci.h` platform hook) |
| `drivers/qemu_bootdisk.c` | QEMU only: a boot disk GUID from the command line, for tests |
| `tools/mkgpt.py` | wraps an A/B disk image into a GPT image |
| `tools/usb-test.py` | the automated QEMU checks |
| `tools/usb-ecm-test.py` | the QEMU checks of the USB Ethernet driver |

Everything in `drivers/usb/` is architecture-neutral and uses only `include/pci.h` (PCI, DMA memory) and
`hal.h` (time, delays). It builds for ARM64 and amd64.

## Design

**One lock, and the waiter reads the events.** A single lock (`usb_lock`, an rmutex, so a task that is ended while it
holds the lock cannot block USB) covers all controllers, devices and transfers. A transfer is queued and
its caller then reads the controller's event ring until the transfer ends, so the stack works before
multitasking starts: the root filesystem is mounted from a USB disk that early. Callbacks of class drivers
run in whichever task is reading the event ring, with the lock held, never in interrupt context. The
interrupt (MSI on the amd64 PC, else INTx), where the platform delivers one, only wakes a task: the one that sleeps for a transfer
([Waiting for a transfer](#waiting-for-a-transfer)), otherwise the `usb` task.

**The controller is always looked at.** Without an interrupt the `usb` task polls the event ring at one of
three rates ([Polling without an interrupt](#polling-without-an-interrupt)). With one it still looks every
100 ms: on a real PC an interrupt can be granted and never arrive (a
legacy line that is not routed the way the configuration register says). When eight such looks have found
events that no interrupt announced, the kernel says so and polls from then on. A stuck or
missing interrupt therefore costs latency, never the keyboard or the disk. The `usb` task also handles
hot plug (port change events, and a look at every root port once a second as a safety net), restarts a
keyboard or mouse endpoint that reported an error, and writes the log file.

**Reading the event ring.** The controller may be writing an entry while it is looked at, so `xhci_events()` reads
the word with the cycle bit first, and the rest of the entry only once that bit says the entry is new. An entry
copied in one go can pair the new bit with the old entry's length.

**Other disks.** Every disk is in the list of disks ([disks-design.md](../system/disks-design.md)) with a read, a write
and a sync function. Only that list calls the write function, inside an erase job or a mounted volume, never for
the disk the system or its log is on, and on virtual machines only.

**Stopping.** Before power-off, a restart by hand or a kexec, `pci_stop_all()` calls the hook that
`xhci_pci.c` registers for every controller it finds: it halts and resets the controller, without a lock or a
sleep, and nothing can be written to a USB disk after it. `hidinput_keyboards()` (`include/hidinput.h`) says how many boot keyboards
are being listened to (one given up after repeated endpoint errors is not counted); any task may ask.

### Waiting for a transfer

The task that asked for a transfer or a command reads the event ring until it is done (`ep_wait()` and
`command()` in `xhci.c`). Commands are rare; a disk transfer is what costs time, three of them for each
command of 64 KB.

| Controller | A transfer is waited for by |
|---|---|
| with an interrupt | spinning for 200 us, then sleeping until the interrupt, at most 10 ms at a time |
| without one | spinning for 3 ms, then sleeping 1 ms at a time |

Without an interrupt the task keeps its core busy for as long as a normal transfer takes: sleeping
sooner would start the next transfer late and lose speed.

With one, the sleeper clears the Event Handler Busy bit and looks at the ring once more before it sleeps,
so an interrupt whose events had been read already cannot keep the next one from being raised. Nothing
is slept on in early boot, in an interrupt, with interrupts off, by the idle task, or by the scanner
while it brings up a device (it gives up the USB lock then). A sleep that ends by time although its
transfer has ended is a lost interrupt: after eight of them the kernel says `transfers end without
their interrupt` and waits as for a controller without one. So does the `usb` task's own check (above).
Errors, the time limit of a transfer and the removal of a device are handled the same way in both cases.

`lsusb` ends with what waiting has cost since the start: the number of transfers waited for, the time
spent spinning, the time asleep and in how many sleeps (and `interrupt lost`).

Measured in QEMU (ARM64 on the host CPU, two cores), reading 96 MB once from a stick whose drive is
slowed down; the speed is the same with and without sleeping on the interrupt:

| Drive limit | Speed | Time spinning, never sleeping on the interrupt | Time spinning, sleeping after 200 us |
|---|---|---|---|
| 25 MB/s | 25.6 MB/s | 92% | 8% |
| 100 MB/s | 111 MB/s | about 88% | about 19% |
| 300 MB/s | 425 MB/s | about 60% | about 31% |

With MSI on the PC machine (q35, emulated, `nec-usb-xhci`) the same read spins for 8% of the time at
25 MB/s and 5% at 100 MB/s. These are QEMU figures, not those of a real controller.

### Polling without an interrupt

Only two kinds of events reach the system through the `usb` task: reports of keyboards and mice, and
changes of ports and hubs. A disk transfer or a command (and so the log written to the stick) processes the
event ring in the task that asked for it, so its speed does not depend on the poll rate. The rate therefore
follows the keyboards and mice (`poll_interval()` in `usb.c`):

| State | Poll every | Looks per second |
|---|---|---|
| a keyboard or mouse reported (or was plugged in) within the last 5 s | 8 ms | about 115 |
| a keyboard or mouse, quiet for longer | 16 ms | about 60 |
| no keyboard or mouse | 100 ms | 10 |

The cost of the middle row: the first report after a pause can reach the system up to 8 ms later than at
the busy rate (half a frame at 60 Hz); every later one is at the busy rate again. No report is lost: a boot
keyboard sends its current state when it is asked, and a mouse adds up its motion. Plugging a device in is
noticed up to 100 ms later when there is no keyboard or mouse. The rates use a plain timed sleep, so they
do not depend on a periodic timer tick.

A PC with a keyboard attached still wakes about 60 times a second when idle. Only an interrupt removes
that; see **Interrupts on a PC** under "Not tested, not done".

**xHCI.** One command ring, one event ring segment on interrupter 0 and one transfer ring per endpoint
(64 entries each). One transfer per endpoint at a time. The driver takes the controller from the firmware
(USB legacy support hand-off, SMIs off), resets it, and gives it the scratchpad pages it asks for. Both
32-byte and 64-byte contexts are handled. A command that times out is aborted, the command ring starts over, and only the slot it was for is
given up: its memory and the buffers given to it are not used again (`usb_buf_release()`); the controller is marked dead only if its command ring does not stop; a transfer that times out or fails stops or resets its endpoint and moves the dequeue
pointer, so the next transfer starts clean.

**Enumeration.** For each connected port: reset (USB 2) or use the trained link (USB 3), Enable Slot,
Address Device, read the device and configuration descriptors (at most 512 bytes), open the endpoints of
the interfaces a class driver wants (up to 8 per interface, `USB_MAX_EP`), SET_CONFIGURATION, attach the class drivers.
Only setting 0 of each interface is looked at. A device with more than one configuration has them read in turn
(at most 4) until one has an interface a class driver wants, and that one is set; with none, the interfaces of
every configuration read are kept, so that a driver loaded later can still take the device. A USB Ethernet
adapter offers RNDIS or a vendor protocol first and CDC Ethernet second, so this picks the second. A device that fails is
tried a second time. If both fail and it is still connected, the port is tried again after 2, 5 and 10
seconds and then every 30 seconds (`drivers/usb/retry.h`), until the device answers or leaves; a new plug
starts over at once. The log says so once at the first failure and once at success, not at every attempt.

**Class drivers.** A class driver is a `struct usb_class` (`usb.h`: match, attach, detach, service, listening) in a
table of at most 8. Mass storage is in it from the start, because the system disk may be on USB. A class driver sees the interface and the device's vendor and product (`struct usb_iface`), so a
driver for one product matches on those. `usb_hid`, `usb_bt` and
`usb_mt7601u`, `usb_cdc_ecm` add themselves with `usb_class_add()` from their `DRIVER(…, DRIVER_USB, …)` start function, which
`usb_init()` calls; with `MODULES=1` they are [modules](driver-modules.md). `usb_init()` may be called again and then
only starts the class drivers loaded since. A class added after devices were enumerated (the system started from a
USB disk, and the modules were read from it) gets its devices this way: a device with an interface the new class
wants and no driver at all is removed and enumerated again by the `usb` task ("brought up again for the usb_hid
driver" in the log). A device that already has a driver, such as a disk with a second interface, is left alone, and
that interface gets its driver when the device is plugged in again.

**Alternate settings.** A driver that needs another interface of its device, in a setting other than 0, calls
`usb_set_interface()` from its attach: the interface must be one that no driver took (`spare`), its endpoints are
added to the slot (Configure Endpoint, the context entries counted over every open endpoint) and SET_INTERFACE is
sent, in that order (xHCI 4.6.6). During attach `struct usb_iface` also points at the whole configuration
descriptor (`cfg`, `cfg_len`), where the driver finds the class-specific descriptors and the other settings.
Only the CDC Ethernet driver uses this; settings are never switched back.

**Locking.** One lock guards the controller, taken for every transfer; `scan_lock`, taken before it, keeps
one scanner of the ports at a time. While the scanner brings up a device nobody else can see yet, it gives
up the controller lock during its sleeps and control-transfer waits (`usb_pause()`), so a device that does
not answer does not hold up disk transfers. Commands keep the lock: there is one command ring.

Every step that fails says so in one line of the kernel log, with what is needed to find the cause
afterwards: the port path, the step, the result, the controller's completion code in words, speed, slot
and route string, e.g. `port 3.1: gave up at "device descriptor (first 8 bytes)": result -1, transaction
error (code 4); low speed, slot 5, route 00001`. A refused Address Device command also prints the
transaction translator fields. The controller's line at start gives its version, port and slot count,
context size, scratchpad pages and whether it was taken over from the firmware.

**Hubs.** Devices form a tree: root ports hold devices, a hub holds its children (`usb_dev.child[]`), and
one function scans the ports of either kind, so a device behind a hub goes through exactly the same
enumeration as one on a root port. What differs is the slot context the controller needs: the route string
(4 bits per hub), the root port number, and for a low or full-speed device behind a high-speed hub the slot
and port of that hub (its transaction translator); the hub's own slot context carries the hub flag, its
port count and think time. USB 2 and USB 3 hubs are handled (descriptor type, port status bits, SET_HUB_DEPTH);
hubs run in single-TT mode. An idle hub costs nothing: its status change endpoint tells when a port
changed, and only then are the ports asked. As a safety net they are also asked every 10 seconds, and
every second if that endpoint is missing or fails. When a hub is unplugged, everything behind it is
removed first, deepest device first, through the normal detach path (held keys are released). Messages
and `lsusb` name a device by its path: root port, then hub ports, e.g. `5.3.4`. Limits: 5 hubs in a row
(the limit of USB itself), the first 15 ports of a hub.

**Keyboard and mouse.** Only interfaces of the boot subclass are taken, and they are used in boot protocol
(SET_PROTOCOL), with one exception. A mouse whose report descriptor has X or Y wider than 8 bits is put into
report protocol and read as its descriptor says (report id, field positions and sizes). Such mice may keep
sending that layout after being asked for the boot protocol (seen with a Razer wireless receiver, `1532:00e0`,
by its symptom and published descriptor): read as a boot report, the buttons work and the pointer does not
move. The log then says `mouse (report protocol)`. If the descriptor cannot be read or SET_PROTOCOL is
refused, the mouse stays a boot mouse. Events have the same form as virtio-input events (Linux evdev codes) and go into the same ring
with `vinput_put()` (`drivers/vinput.h`), so they get the same treatment and order; `vinput_init()` (`drivers/input.c`) calls
`usb_init()`. The driver sends exactly one press and one release per key, left and right modifiers as
separate keys, and does no repeat and no character translation. A boot mouse reports relative motion,
sent as `EV_REL` like a virtio mouse; speed and the other Mouse settings are applied by the display server.
The ring keeps room for releases; the driver's part is that no key stays held: when a keyboard is
unplugged, or its endpoint is given up after five errors in a row, releases are sent for every key still
down.

**Mass storage.** Bulk-only transport with the SCSI commands INQUIRY, TEST UNIT READY, REQUEST SENSE,
READ CAPACITY(10), MODE SENSE(6), READ(10), WRITE(10) and SYNCHRONIZE CACHE(10), 64 KB per command through one bounce
buffer per disk (a caller's buffer needs no alignment and never meets the controller). Errors follow the
transport's rules: a stalled data stage is cleared and the status still read, anything inconsistent
triggers reset recovery (class reset, both endpoints cleared). No read or write is retried; "unit
attention" after the disk was accepted retires it (below). Up to four disks are tracked.

**Write protection.** At attach the driver reads the WP bit of the MODE SENSE(6) header (all pages, then
page 0 for a device that refuses that; 192 bytes asked, at least 3 received). A device that rejects both, or
answers too short, is taken as writable, and its writes fail by themselves if it is not. A protected disk is
marked `DISK_F_READONLY` in the disk list (a volume on it mounts read-only, and it cannot be erased), a root
view on it is `BLK_READONLY`, and neither WRITE nor SYNCHRONIZE CACHE is ever sent to it: every write answers
`BLK_EROFS`. The switch is read only at attach: after moving it, plug the stick in again.

**A write-protected boot stick** starts, with its SenFS volume mounted read-only: reading and logging in work,
whatever has to be saved is refused, no kernel log is written (the log says why, once) and updates cannot be
installed. The volume must have been set up while writable: a blank one cannot be formatted. One case does
not end well: a system slot that is still on trial cannot be confirmed, so it restarts when the time for that
is over.

**The root view.** The kernel uses one window on one USB disk: the whole disk or one partition
(`usb_root_open()`). It is a `struct blockdev` (`include/hal.h`): 512-byte sectors counted from the start
of the view, up to 128 sectors per call, `BLK_WRITE_CACHE | BLK_REMOVABLE` (a write-protected disk has
`BLK_READONLY` instead of the first). `sync()` sends SYNCHRONIZE
CACHE; a disk that does not know the command is not asked again and the call succeeds. The updater
(`struct update_port`) addresses bytes from the start of the same view, and the A/B system area inside it
is write-protected by the shared guard of `include/ab.h`, as on virtio-blk. `block_shutdown()` flushes the
view and refuses later writes. If the system disk is pulled, the kernel log says so, its slot is never
handed to another disk, and every read and write answers `BLK_ENODEV` from then on.

**A disk pulled while it is used.** A controller need not complete the transfer that was under way (QEMU's
does not), and the usb task cannot remove the disk while the transfer's task holds the lock. So a wait that
takes more than a few milliseconds looks every 20 ms whether the device is still there: the connection and
change bits of its root port, and, after a hub on the way has reported a change, that hub's port (not while
another device is being brought up, and not for a hub that has to be polled). A device that is gone gets
100 ms for the controller to end the transfer itself, then the driver gives it up and stops the endpoint. No
further transfer is started for it, and the failed request and every later one answer `BLK_ENODEV`, so a file
system stops at once. A device that is present is never given up this way: a slow stick keeps the full time
limits (20 s for data, 5 s for a status, 30 s to empty its cache).

**What the kernel may write.** One function sends WRITE commands (`disk_write()` in `usb_msc.c`), and it
has two callers, each bound to a window that was opened once: the root view, behind the write guard, and
the log extent (below). Both lie on the same disk; opening a second window on another disk, or one that
overlaps the first, is refused. Every other USB disk can only be read, and only for its partition table.

**When the kernel refuses to use a disk.** Each rule exists so that wrong data can never reach a disk:

- A read or write counts only if the device moved every byte and reports no residue. A device that ends
  a transfer early and still reports success is retired: no further read, write or sync.
- "Unit attention" after a disk was accepted means its medium may have changed (a card reader) or the
  device restarted. What the kernel knew about it no longer holds, so the disk is retired rather than
  written at addresses that belonged to the old medium. Nothing is retried.
- A disk with removable media (a card reader such as the MacBook's `05ac:8406`) is kept also while it is
  empty: `[usb-storage] 05ac:8406 "...": card reader, no card`. The usb task sends it TEST UNIT READY every
  2 seconds (`usb_msc_service()`, the rules in `drivers/usb/medium.h`): a card put in is read (size, write
  protection) and listed as a disk, one pulled or changed is taken off the list and its old list entry stops
  working. A card that cannot be used is not tried again until it is pulled. This is not done for the system
  disk or the disk that holds the log, nor while the boot disk is still being chosen (disks are numbered then,
  and a card that appears or goes would renumber them). A card is a disk like any other USB disk: nothing is
  mounted or written unasked.
- The boot disk is the one disk with the loader's GPT disk GUID. If two disks carry that GUID (a copy of
  the stick is plugged in), none is used for the root or the log and the kernel log says so. The choice
  is made only after the set of disks has been stable for half a second, at least a second after the
  controller started, so that all disks present at start are compared whatever order they answer in. A
  copy that is plugged in after the choice was made is not noticed: keep no copy of the stick attached.
- A partition table is used only if the header and the entry array pass their checksums, and a partition
  only if it lies between the two copies of the table and no other entry overlaps it.
- A command that fails without the device being able to say why (REQUEST SENSE fails too) retires the disk.
- The kernel never newly gives the controller access to memory (PCI bus mastering) before it is reset: the
  access is left as the firmware had it during the hand-off, switched off before the halt and reset,
  switched on after the reset, and off for good if the controller stops answering.
- Every piece of memory the controller reads or writes (rings, contexts, scratchpad pages, data buffers)
  is allocated below 4 GB, also on a machine whose kernel heap reaches above it, so a controller without
  64-bit addressing needs no special case. The controller's line at start says whether it has it.
- On the PC, QEMU's configuration ports (the boot disk GUID for tests) are touched only when the CPU reports
  a hypervisor.

## USB Ethernet (CDC ECM)

`drivers/usb/usb_cdc_ecm.c` drives USB Ethernet adapters of the CDC Ethernet Control Model (USB CDC 1.2, ECM 1.2),
written from the specifications. It matches the communication interface (class 02, subclass 06, protocol 00) and
gives an `en` interface ([netif.md](netif.md)) that gets its address by DHCP like any other.

- **Descriptors** (`usb_cdc_ecm_desc.c`, pure, tested on the host): the Union functional descriptor names the data
  interface; the Ethernet Networking functional descriptor gives the string with the MAC address (12 hex digits)
  and the largest frame, which sets the MTU (1500 when it says 1514 or nothing usable). The data interface has no
  endpoints in setting 0; the first setting with a bulk IN and a bulk OUT endpoint is chosen
  (`usb_set_interface()`).
- **Start**: string descriptor 0 for the first language, the MAC string in that language, the data setting, then
  SET_ETHERNET_PACKET_FILTER with directed, broadcast and all-multicast frames (an adapter that refuses it is still
  used). Log: `[usb] port 5: Ethernet adapter 52:54:00:12:34:57`.
- **Frames**: one Ethernet frame without CRC per bulk transfer. Received frames are copied, under the USB lock,
  into a ring of 8; the `usb-ecm` task hands them to the network stack and registers and removes the interface, so
  the USB lock is never held while the stack's lock is taken. A frame sent whose length is a multiple of the
  endpoint's packet size gets one byte of padding instead of a zero-length packet. A stalled endpoint is cleared;
  a listening endpoint that keeps failing is given up after 5 tries.
- **Link**: NETWORK_CONNECTION notifications on the interrupt endpoint set the link. The link is up until a
  notification says otherwise, because some adapters (QEMU's among them) never send one, and an adapter without
  the endpoint is taken as always up.
- **Limits**: one adapter at a time (a second one is left without a driver); no multicast filter list, no power
  management, no statistics from the adapter. Adapters that offer only a vendor protocol (most Realtek and ASIX
  ones in their first configuration) work only when they also offer CDC Ethernet as another configuration.

Tested in QEMU (`usb-net`, full speed, behind `nec-usb-xhci` on the PC machine): `tools/usb-ecm-test.py <build dir>`
checks that the CDC configuration is chosen, the MAC address, the lease, a ping to the gateway, a file fetched with
`wget` from an HTTP server on the host, SSH with a key, scp of 2 MB in both directions (about 1.4 MB/s up and
6 MB/s down), and that pulling the adapter removes the interface and plugging it in again gives a new one with a
lease and SSH. Not run on a real adapter.

## The boot stick

    GPT
      EFI system partition (FAT)     the UEFI loader, the kernel and the system image (amd64 branch)
      MeoOS partition                 type 18443b15-07ab-4dae-8991-ee8e8c72ff56
                                     the A/B disk layout of include/ab.h, unchanged: superblock, boot
                                     state, slot A, slot B, data (littlefs)

`usb_root_find(disk_guid)` chooses the root view. With a GPT disk GUID (the UEFI loader passes the GUID of
the disk it booted from) only that disk is considered and only its MeoOS partition is opened: an internal
drive or another stick is never read past its partition table and never written. With no GUID (QEMU
development, no loader) it takes the first USB disk that has a MeoOS partition, else the first disk with no
partition table at all, whole. A disk that has a partition table but no MeoOS partition is never used.
The GPT header checksum is verified; the checksum of the entry array is not (an entry is only accepted
if it lies inside the disk).

A boot disk (chosen by GUID) must have **exactly one** MeoOS partition; with none or several, no data disk is
used and the log says which. Its partition is never formatted by the system when blank (`BLK_KEEP_BLANK`),
unless bit 48 of its GPT attributes (`USB_C3OS_ATTR_FORMAT_BLANK`) says that it starts empty: `tools/mkgpt.py`
sets that bit for an A/B image and for `--data-mb`, not for `--disk-sectors`
([stick-layout.md](../system/stick-layout.md)).

`make usb-stick` builds such an image with `tools/mkgpt.py`; its EFI system partition is empty until the
UEFI loader exists. The tools write image files only.

## The kernel log on the stick

A PC without a serial port shows its kernel log only on the screen. So that a failed start can be read
afterwards on another computer, the kernel copies its log to the file `SENOS/KERNEL.LOG` on the EFI system
partition of the disk it was started from.

- **The kernel never changes the FAT file system.** The image tool makes the file with its full size in
  one contiguous run of clusters. `usb_log_attach()` finds the disk by its GPT disk GUID, the EFI system
  partition on it, and then reads the FAT (read-only code: FAT32, 512-byte sectors) to find the file. It
  checks that the size is a whole number of clusters and at least 64 KB, that every cluster is followed
  by the next one and the last one ends the chain, and that the run lies inside the partition. Only then
  is the run opened as the log extent, and the kernel writes sectors inside it and nowhere else. If any
  check fails, or there is no disk GUID, nothing is ever written.
- **A write-protected stick** gets no log: the kernel says so once and writes nothing.
- **About once a second** the `usb` task takes the new lines of the kernel log (`klog_next_line()`),
  puts the uptime in front of each, writes the sectors that changed and sends SYNCHRONIZE CACHE. Nothing
  is written when there is nothing new.
- **Format, for now:** plain text from the start of the file at every start. The text ends at the first
  zero byte; what follows is left over from an earlier, longer log. When the file is full, logging stops.
  A write error ends logging for good. The shared format of the PC port's log files (with the previous
  start's log and the firmware stage's log in files of their own) will replace this; all log text reaches
  the file through one function, `usb_log_bytes()`.
- **Limits.** Lines printed before the first copy are taken from the kernel's 4 KB log ring: on a start
  that prints more than that before USB is up, the oldest lines are missing and the file says how many
  bytes were lost. A kernel that stops (a panic, a hang in early start) writes nothing more: the last
  second of log can be missing, and nothing of a start that dies before USB works is on the stick.

Who attaches the log: `soc/qemu-pc/platform.c` with the loader's disk GUID, and for tests
both QEMU platforms: QEMU can pass a boot disk GUID as a loader would
(`-fw_cfg name=opt/c3os/boot-disk-guid,string=<32 hex digits>`, read by `drivers/qemu_bootdisk.c`), and then
only the disk with that GUID is used for the root and the log, exactly as on a PC. Without the option the
ARM64 platform takes the image the root was found on, and the PC platform uses no USB disk at all.

## ARM64 QEMU: PCI

`soc/qemu-virt/pci_host.c` reads QEMU's device tree (left at the start of RAM, 0x40000000): the
`pci-host-ecam-generic` node gives the ECAM area, the bus range, the 32-bit memory window from which the
PCI core assigns BARs (no firmware does it when QEMU starts the kernel directly), and the interrupt map of
the four INTx lines, which are level-triggered GIC interrupts shared between devices. There is no MSI on
this platform (the GICv2m frame is not driven).

`arch_map_io()` on ARM64 reaches the first gigabyte only, and QEMU puts the ECAM area above 4 GB by default.
The make targets therefore start QEMU with `-M virt,highmem-ecam=off`, which places it at 0x3f000000.
Without the option the kernel says so and runs without PCI.

## On a real PC: what was reviewed, and what to expect

**First start on a PC, 2026-12-25** (Intel 500 series xHCI 1.20: 21 ports, 34 scratchpad pages, 32-byte
contexts; started from a stick through the firmware): the controller came up and was polled (no
interrupt), a high-speed hub, a full-speed hub below a high-speed hub with a keyboard and a mouse on it
(the transaction translator path), a USB 3 hub and a keyboard plugged in and pulled later all worked; the
system ran from the MeoOS partition of the stick at high speed and the kernel log was on the stick
afterwards, without an error line.

**Later on the same PC, 2026-12-26:** the system ran from a USB 3.0 stick at SuperSpeed, with a SuperSpeed hub
also connected; the boot log said that there is no DMAR table (no DMA remapping). Not yet run on hardware:
low-speed devices, 64-byte contexts, a firmware that owns the controller at hand-over.

The table is the review that was made before the first start, by reading the code against the xHCI and USB
specifications (QEMU has only a USB 1.1 hub); "read only" there means "not run in QEMU".

| Path | What the code does | State |
|---|---|---|
| Slot context of a device behind hubs | route string (4 bits per hub, port numbers above 15 as 15), root port of the first hub, speed from the hub's port status | read against xHCI 4.5.1 / 6.2.2; the route string is exercised in QEMU |
| Low/full-speed device behind a high-speed hub | TT hub slot = that hub's slot, TT port = the hub's port; a full-speed hub nested below inherits both for its own children; MTT bit 0 (single TT) | read only: QEMU cannot run it |
| The hub's own slot context | hub bit, port count, and for a high-speed hub the TT think time, in the Configure Endpoint command before any child is addressed | hub bit and port count run in QEMU; think time read only |
| Control endpoint packet size | 8 for low speed, 64 for high speed, 512 for SuperSpeed; full speed starts with 8, reads the first 8 descriptor bytes and corrects the size (Evaluate Context) | full speed with 8 and 64 run in QEMU |
| Interrupt endpoint interval | high/SuperSpeed: `bInterval - 1`; low/full speed: milliseconds rounded down to a power of two, as an exponent of 125 us | read against xHCI 6.2.3.6; full speed runs in QEMU |
| USB 3 hubs | descriptor type 0x2A, SuperSpeed port status bits, SET_HUB_DEPTH | read only |
| Firmware hand-off | USB legacy support: request ownership, wait up to 1 s, take it anyway; all SMI enables off, pending SMI events cleared | read only (QEMU has no such capability) |
| 64-byte contexts, scratchpad buffers, port power | context size from HCCPARAMS1; scratchpad array and pages of the controller's page size; port power switched on | read only (QEMU: 32 bytes, no scratchpad) |
| Interrupt | INTx through the PIC if the platform routes it; if it never arrives the stack polls (see above) | the fallback is the same code that runs without an interrupt |

**DMA remapping (VT-d).** MeoOS does not program an IOMMU. If the firmware hands the machine over with
DMA remapping still enabled, the controller cannot reach the kernel's memory and the first command fails:
the log shows `command 9 timed out, controller disabled` right after the controller's first line. Firmware
normally switches remapping off when the operating system takes over; the board tried has no DMAR table.
If that line appears on another one, turn VT-d off in the firmware set-up. (Checking the DMAR table and the
remapping hardware's status register at start belongs to the PC port's ACPI code, **Planned** there.)

**What a failure looks like in the log.** No controller line: the controller was not found or its
registers could not be mapped (a BAR above 4 GB). `firmware did not release the controller`: informational,
the kernel continues. `Address Device failed ... transaction error`: the device did not answer after its
port reset; for a device behind a hub the line shows the TT fields that were used. `gave up at "..."`: the
enumeration step and the completion code. `events arrive without their interrupt`: the interrupt line is
not delivered; USB keeps working by polling. `THE SYSTEM DISK WAS REMOVED`: the stick lost its connection
(a SuperSpeed link that drops: try a USB 2 port).

## Tested

A kernel built with `USB_TEST_ABORT=1` (never for use) starts no command for the first Disable Slot, so the
command times out; run the tests on it with `USB_TEST_ABORT=1` in the environment too, and they require that
the command was aborted and nothing else was disturbed. A kernel built with `USB_NO_IRQ=1` (tests only)
requests no interrupt, so the polled path that the tried PC uses runs in QEMU; the tests are the same.

`tools/usb-test.py <build dir>` boots headless QEMU machines with an xHCI controller (`qemu-xhci`; `nec-usb-xhci` on the PC machine, for its MSI)
and checks the cases below.
All pass on ARM64 (`virt`, two cores, emulated and on the host CPU) and, with `--amd64`, on the PC
machine (`q35`, one core, 6 GB of RAM so that the heap reaches above 4 GB, emulated, started with `-kernel`). The three `wp-*` cases have been run on the host CPU only on ARM64:

| Case | What it shows |
|---|---|
| `enumerate` | a hub, a hub on that hub, keyboard, mouse and disk are all found; no step gives up |
| `input` | key presses and mouse motion from the USB devices reach the input ring; no release is lost |
| `hotplug` | a keyboard plugged into the second hub is taken; pulling that hub removes it and everything on it |
| `root` | with no virtio disk, the system runs from the MeoOS partition of a stick-shaped image behind two hubs |
| `logfile`, `logtext` | `SENOS/KERNEL.LOG` is found and accepted; after the run the image's file holds the kernel log as text |
| `espintact` | no byte of the EFI system partition outside the log file's own sectors has changed |
| `waits` | `lsusb` counts the transfers waited for; no interrupt was found missing |
| `interrupt` | the controller got the expected interrupt: MSI on the PC machine, INTx on ARM64 and with `MSI=0`, none with `USB_NO_IRQ=1` (give the same variable to the script) |
| `poweroff`, `persist` | the system powers off with its disk on USB; a file written before is there at the next start |
| `copies` | with a copy of the stick beside the stick (the same disk GUID) no USB disk is used and none is written |
| `badtable` | a stick whose partition entries fail their checksum is not used and not written |
| `others` | two more USB disks (a foreign partition table, and a second stick with a MeoOS partition and log file that is found first but has another disk GUID) are unchanged byte for byte |
| `wp-listed`, `wp-root`, `wp-intact` | read-only drives: the disks are reported as write protected; a set-up stick starts, is read, refuses a write without log noise and powers off; its image and a second protected disk are unchanged byte for byte |
| `pull` | the system disk is pulled while it is written, read and idle, on a root port and behind a hub (the drive is throttled, so a transfer is under way): the removal is reported and `lsusb` answers within 5 s, and a write under way fails with "No such device". `USB_CASES=pull` runs only these |
| `layout`, `update` | a stick of [stick-layout.md](../system/stick-layout.md) at full size is mounted and written; after a new system partition the table is the same and the files are there |
| `blank`, `damaged`, `newer`, `nodata`, `twodata` | a data partition that is blank, has lost its superblocks, needs a newer SenFS, is missing or exists twice: the table and the partition are unchanged, the SSH server does not run |
| `newerro`, `readonly` | a volume with an unknown read-only feature is not written |

In the stick cases QEMU passes the stick's GPT disk GUID to the kernel as a loader would
(`drivers/qemu_bootdisk.c`), so the rule "only the disk the system was started from" is the one a PC runs.

QEMU's `usb-hub` is a USB 1.1 (full-speed) hub with 8 ports, so everything behind a hub runs at full speed.
The stick without hubs runs at SuperSpeed (`make qemu-usb`).

Checked by hand on the earlier base of this code (2026-12-24, QEMU 11.2), not repeated by the tool: typing
and the pointer in the desktop through USB devices, a held key released when its keyboard or hub is pulled,
two controllers, a high-speed-only controller, the A/B layout on
the USB disk, the boot disk chosen by GPT disk GUID and a wrong GUID leaving the disk alone (amd64, with a
test patch), enumeration on amd64 `q35`.

Started by UEFI firmware (OVMF in QEMU, 2026-12-25, by hand): a stick image made with `tools/mkgpt.py` and
`tools/mkesp.py` (`EFI/BOOT/BOOTX64.EFI`, `SENOS/KERNEL.LOG` of 4 MB), attached only as `usb-storage` on
`qemu-xhci`, keyboard behind two hubs. The firmware starts the image from the stick, the kernel takes the
controller, finds the root by the disk GUID the firmware reported, accepts the log file, and a file
written before a power off is there at the next start.

Not provoked in QEMU (its devices do not misbehave that way), checked by reading only: a transfer that
ends early, a medium change, a controller that stops answering.

## Not tested, not done

- **Real hardware**: see "On a real PC"; one PC only. Low-speed devices behind hubs, a firmware hand-off with
  the firmware still owning the controller and 64-byte contexts have never run.
- **amd64 without a disk GUID.** `soc/qemu-pc/platform.c` looks for the boot stick only when it has a disk
  GUID: from the UEFI entry (`boot_disk_guid()`), or in tests from QEMU's command line. Started by
  Multiboot without the option, no USB disk is used and no log is written.
- **An automated UEFI test.** The OVMF run above was made by hand; a make target for the stick image and a
  test that repeats it are **Planned** with the PC port. With OVMF and no variable store, the firmware
  itself saves its variables as a file `NvVars` on a FAT partition it finds, also on another disk: that is
  the firmware writing, not the kernel, and has to be kept apart when disks are compared.
- **Interrupts on a PC.** The controller is asked for MSI first ([drivers.md](overview.md#message-signalled-interrupts)),
  which has run in QEMU only. The PC tried grants no INTx line (boot log `no interrupt, polling` with a
  kernel without MSI), so whether its controller's messages arrive is not known.
- **Boot protocol only.** Devices that offer no boot interface, extra keys, and high-resolution or
  horizontal scrolling are not supported. Caps Lock and Num Lock LEDs are never set (the state lives above
  the input ring).
- **Disks.** 512-byte sectors only, at most 2 TB (no READ CAPACITY(16)).
- **The log file**: see its limits above. It is written through a format that will change.
- **Endpoint give-up path.** The release of held keys after five endpoint errors is implemented but could
  not be provoked in QEMU.
- **ARM64 stage loader.** `make qemu-ab` still boots from virtio-blk: the stage loader has no USB driver.
  On a PC this job belongs to the firmware and the UEFI entry.
- **Streaming devices** (cameras): isochronous transfers, and alternate settings switched while the device runs, are on branch `usb-isoch`,
  written and not built.
