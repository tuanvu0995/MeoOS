# Wi-Fi

Wi-Fi in c3os: the core in `lib/wifi/` (scanning, joining a WPA2-Personal or open network, carrying Ethernet
frames), the Wi-Fi service that owns the adapter, drivers for the MT7601U USB adapter and the Broadcom BCM43602
of the MacBook Pro 13 (Early 2015), the `wifi` command, the
Wi-Fi sign on the bar with its popup, the Wi-Fi tile of Quick controls and the Wi-Fi page of System Settings.

**State: the core, the service and the user interface are tested against simulated adapters and networks. The
MT7601U driver starts the chip (firmware, MAC address, transmit) but receives nothing yet, so no real network
has been joined** ([The MT7601U](#the-mt7601u)). **The BCM43602 driver has joined a WPA2-PSK network on a MacBook Pro
13 (Early 2015), with DHCP and SSH over it** ([The BCM43602](#the-bcm43602)).

## Parts

```mermaid
flowchart TB
    ui["bar and Quick controls (gui/wifi.c), System Settings (prefs/wifi.rs)"] -- "wifi_service_view/ask, C3_wifi_*" --> svc
    cmd["wifi command"] --> svc
    svc["Wi-Fi service (kernel/wifi.c): one task, remembered networks, netdev"] -- "wifi.h: requests, send" --> core
    core -- "events, received frames" --> svc
    svc -- "wl interface, link up: DHCP" --> net["net/netdev.c"]
    subgraph lib["lib/wifi/"]
        core["core.c: scan results, connection, what may pass"]
        mlme["mlme.c: scan by channel hops, authentication, association, 802.11 data frames"]
        wpa["wpa.c: 4-way and group key handshakes"]
        sha["sha1.c: HMAC, PRF, PBKDF2"]
        core --> mlme
        core --> wpa --> sha
    end
    wpa --> aes["lib/aes.c"]
    core -- "wifi_drv.h, FullMAC" --> full["driver: the chip joins by itself (bwfm)"]
    mlme -- "wifi_drv.h, host-managed" --> host["driver: the chip moves 802.11 frames (usb_mt7601u)"]
```

| File | What it is |
|---|---|
| `include/wifi.h` | the interface of the core: requests, events, frames |
| `include/wifi_drv.h` | the interface for drivers |
| `include/wifi_service.h`, `kernel/wifi.c` | the service: what drivers hand over, what the bar reads, the `wifi` command, the system calls |
| `drivers/usb/usb_mt7601u*.c` | the MT7601U driver, a [module](driver-modules.md) |
| `drivers/wifi/bwfm*.c`, `drivers/wifi/bwfm.h` | the BCM43602 driver, a [module](driver-modules.md) |
| `gui/wifi.c` | the sign on the bar, its popup and the Quick controls tile |
| `sdk/rust/meokit/src/wifi.rs`, `rust/c3apps/src/apps/prefs/wifi.rs` | the Wi-Fi page of System Settings |
| `tests/host/wifi_test.c`, `tests/host/mt7601u_test.c`, `tests/host/bwfm_test.c` | the simulated adapter and access point; the drivers' pure parts |

The core has no tasks, locks, timers or allocation. One task owns a host and calls `wifi_tick()` at least every
100 ms, `wifi_rx()` and the other driver reports, and the requests: the service's task. One adapter.

## The service

A driver hands its adapter over with `wifi_service_add()` and its received frames with `wifi_service_rx()` (any
task, a USB completion too: they are queued). A FullMAC driver reports what its chip did with
`wifi_service_report()`: a network found, the scan done, joined, the join failed, the link lost; these go through
the same queue, so the core hears of them from the service's task only. The call is false when the queue is full:
the driver keeps the report and tries again. The service task starts the adapter, registers it with the network
as a `wl` interface (`wl` and a number) and sets the link up once joined, which starts DHCP like on Ethernet.

* **Remembered networks.** A network is remembered once a join the user asked for worked: its name and password
  in `/data/system/wifi`, mode 0600, at most 16. Not joined, the service looks for them every 30 s and joins the
  strongest in range; a lost link is joined again after 2 s. `leave` stops that until the next join.
* **Settings.** `wifi.on` (default 1): 0 leaves the network and stops scanning and joining; the requests are
  refused. `wifi.ask` (default 1): 0 lets the service join the strongest open network by itself when no
  remembered one is in range.
* **The bar never waits.** At the end of each round the task copies what it shows (status and list) for
  `wifi_service_view()`; `wifi_service_ask()` leaves a request that the next round carries out.
* **System Settings** uses the calls 0x1150-0x1155 ([syscall-design.md](syscall-design.md)); any other program
  gets `-EPERM`. A password goes in only, never out.

```
wifi                         the adapter, the state and the networks in range
wifi scan                    look again
wifi join <name> [password]  join; no password: the remembered one, or an open network
wifi leave                   leave, and join nothing by itself until the next join
wifi forget <name>           forget a remembered network
```

## The user interface

Design: `docs/design-system.md` (the bar, Quick controls, System Settings).

* **The bar.** The Wi-Fi sign is left of the sound sign, only with an adapter: the signal in four steps over a
  faint full sign, a yellow dot while joining, faint when not joined, crossed out when off. A click opens the
  popup: the switch, the network joined (or being joined, with a cross that stops it), the networks in range
  with a lock on secured ones, "Other network..." and "Wi-Fi settings..." (both open System Settings). A click
  on a secured network not remembered opens a password field under it (Show, Cancel, Join; "Wrong password."
  when the join failed for that).
* **Quick controls.** A Wi-Fi tile with the network's name, "Not joined" or "Off"; a click is the switch.
* **System Settings, Wi-Fi.** The two settings, the table of networks (name, signal, security, Joined or Join),
  and Forget, Join other... (name and password) and Details.

`make DESIGN_SAMPLE=1` builds a system whose service shows the networks of the design boards instead of an
adapter: `wifi sample connected|connecting|nearby|none|settings` picks one, and a password that starts with
"wrong" fails as a wrong password.

## Two kinds of driver

| | FullMAC | Host-managed |
|---|---|---|
| Joining | `connect()`, answered by `wifi_connected()` | `set_channel()`, `tx_mgmt()`; `mlme.c` does the rest |
| Data frames | Ethernet II | 802.11, built and unpacked by `mlme.c` |
| Scanning | `scan()`, answered by `wifi_scan_result()` and `wifi_scan_done()` | by the core: `set_channel()`, probe requests through `tx_mgmt()`, beacons through `wifi_rx()` |
| Also | | `set_bssid()` before a join |
| Both | `set_key()`, `tx()`, `disconnect()`; `start()` (optional: power and firmware) | |

Encryption of data (CCMP) is the chip's job in both.

## A connection

```mermaid
sequenceDiagram
    participant C as core
    participant A as access point
    Note over C,A: host-managed only
    C->>A: authentication (open system)
    A->>C: accepted
    C->>A: association request with the RSN element
    A->>C: accepted
    Note over C,A: WPA2, both kinds
    A->>C: message 1 (ANonce)
    C->>A: message 2 (SNonce, RSN element, MIC)
    A->>C: message 3 (RSN element, group key, MIC)
    C->>A: message 4
    Note over C: keys installed, WIFI_EV_CONNECTED
```

The service tells a wrong password (the access point goes silent or leaves after message 2) from a network that
does not answer.

## Security rules

* WPA2-PSK with CCMP, or an open network the caller asked for by giving no password. A password never falls back
  to an open network. WEP, TKIP, enterprise and WPA3-only networks are refused.
* The RSN element in message 3 must be the one in the beacon.
* A key is installed once: a repeated message 3 is answered and nothing else (the KRACK attacks).
* A message 1, which carries no MIC, changes only the handshake in progress, not the keys in use.
* No data is sent or delivered before the keys are installed. A host-managed driver keeps the Protected bit on
  decrypted frames, and unencrypted data on a WPA2 network is dropped; a FullMAC driver must do that itself.
* Fragmented and A-MSDU frames are dropped.
* **Not done:** protected management frames, so a forged deauthentication disconnects, and networks that
  require them are refused.

## The MT7601U

MediaTek (Ralink) MT7601U USB adapters, `148f:7601`: 802.11n 1x1, 2.4 GHz, host-managed. The driver
(`drivers/usb/usb_mt7601u.c`, the radio in `usb_mt7601u_phy.c`, frame layouts in `usb_mt7601u_frame.c`) was
written from the chip's registers and the start-up order of the Linux driver (`drivers/net/wireless/mediatek/
mt7601u`), used as a reference only.

* **Firmware.** `mt7601u.bin` from linux-firmware, unmodified, is carried by the driver module
  (`drivers/usb/usb_mt7601u_fw.c`), so only a system with the dongle loads it; its licence is in `third_party/firmware/`. The driver uploads it
  through the chip's DMA engine at every start, also when the chip kept the firmware from an earlier one (the
  USB port keeps power over a restart).
* **Endpoints.** Registers through vendor requests on endpoint 0; MCU commands on the first bulk OUT and their
  answers on the second bulk IN; frames out on the third bulk OUT, received frames on the first bulk IN. The USB
  core now opens up to 8 endpoints per interface (it opened 4) and tells a class driver the vendor and product.
* **Encryption.** The chip does CCMP with the keys the core installs; the driver checks the packet numbers of
  received frames (replays are dropped).

**What works on a PC:** the module loads, the firmware runs ("0.1.00 build 7640"), the MAC address is read
from the eFuse, the adapter becomes a `wl` interface, probe requests go out (the chip's transmit counter counts
them), and Ethernet keeps working next to it.

**What does not:** nothing is received. The receive transfer never completes, the chip's receive counters stay
0 with every filter off, its busy-channel counter is 0 and its temperature sensor reads 0, on every channel, so
the radio's receive side appears not to be powered or not to be started; the same adapter works under Windows
on the same PC. All register tables and the start-up order match the Linux driver except two calibration steps
that are not done (`tssi_dc_gain_cal` and the first `temp_comp`). Tried without effect: the RF bypass values of
Linux, a fixed channel, a 20 MHz crystal setting, eleven antenna and GPIO settings in `WLAN_FUN_CTRL`, a fresh
firmware upload, unplugging the adapter. A full WLAN reset at start stops the MAC from starting. Next steps: add
the two missing calibrations, and compare with a USB capture (usbmon) of Linux starting the same adapter.

## The BCM43602

Broadcom BCM43602, `14e4:43ba`: 802.11ac 3x3, 2.4 and 5 GHz, FullMAC, on PCIe; the Wi-Fi of the MacBook Pro 13
(Early 2015). The driver (`drivers/wifi/bwfm.c`; the backplane in `bwfm_chip.c`, the bytes on the rings in
`bwfm_msg.c`) was written from OpenBSD's bwfm(4), ISC licence ([third-party-notes.md](third-party-notes.md)).
It is a [module](driver-modules.md): `bwfm.kmod` is loaded only on a machine with that PCI device.

* **Firmware.** `brcmfmac43602-pcie.bin` (linux-firmware) is not in the repository and not in the image; the user
  adds it in Software, Drivers ([firmware.md](firmware.md)). The
  driver reads `/data/firmware/brcm/brcmfmac43602-pcie.bin` (at most 1 MiB) and, when it is there,
  `/data/firmware/brcm/brcmfmac43602-pcie.txt` (the board's NVRAM text, optional). Without the firmware it logs
  `[bwfm] firmware /data/firmware/brcm/brcmfmac43602-pcie.bin not found: the Wi-Fi chip is left alone` and
  does not touch the device. Files are read with `vfs_load()` (`include/vfs.h`), which the Bluetooth firmware
  and the module loader use too.
* **Putting the firmware there.** There are two ways.
  * *With a new stick.* Build the image with `make SOC=qemu-pc PC_FIRMWARE=<folder> pc-image`, where the folder
    is outside the source tree and holds `brcm/brcmfmac43602-pcie.bin` (and, if wanted, the `.txt`). Its files go
    to `/data/firmware/` of the stick's volume ([stick-layout.md](stick-layout.md#what-is-written-when)). This
    reaches the stick only with a **full** write, which erases it. An update write keeps the volume, so a stick
    that already has the firmware keeps it, and one that does not still has none.
  * *On a system that already runs.* Put the file on a FAT32 USB stick, open that stick in Files (it is mounted
    under `/volumes/<label>`), then in Terminal run `su`, `mkdir -p /data/firmware/brcm`,
    `cp /volumes/<label>/brcmfmac43602-pcie.bin /data/firmware/brcm/` and `reboot`. Where there is a wired
    network and [SSH](pc-boot.md#using-the-pc-over-ssh) is set up with a key for root, instead run
    `ssh root@<address> mkdir -p /data/firmware/brcm`,
    `scp -O brcmfmac43602-pcie.bin root@<address>:/data/firmware/brcm/` ([scp.md](scp.md)) and restart.
* **IOMMU.** The driver asks `iommu_translation()` first and leaves the chip alone unless DMA is not remapped.
* **Start.** At load time: find the cores in the chip's enumeration ROM (through the 4 KB backplane window of
  BAR0, moved with PCI configuration register `0x80`), halt the ARM CR4, reset the chip through the watchdog,
  read the RAM size from the CR4 banks (or the firmware's own), and hand the adapter to the service. When the
  service starts it: the firmware and NVRAM go into the chip's RAM (BAR2), the CPU starts, and the firmware
  writes the address of its shared structure into the last word of RAM (waited for up to 2 s).
* **Rings (msgbuf).** Five common rings in host memory: control submit 32 x 40 bytes, receive post 64 x 32,
  control complete 32 x 24, send complete 64 x 16, receive complete 64 x 32; one flow ring of 64 x 48 for
  sending, created on a join and deleted when the link is lost. The ring indexes are in host memory when the
  firmware offers it, else in the chip's RAM. Buffers of 2 KB: 63 for receiving, 8 for events, 63 for sending,
  and an 8 KB one for command answers, all named to the firmware by a number (never by an address in a message
  the firmware sends back). The doorbell to the chip is PCIe core register `0x140` (BAR0 `0x2140`).
* **Interrupts.** MSI if there is one, else INTx; the handler masks the mailbox, acknowledges and wakes the
  driver's task, which reads the completion rings. With no interrupt the task polls every 100 ms (10 ms while
  scanning or joining).
* **Operations.** Start: event mask (join, link, authentication, association, deauthentication,
  disassociation, scan results), `mpc` 0, up, infrastructure mode, `sup_wpa` 0 (the core does the handshake).
  Scan: `escan` (active, all channels); each result becomes a `struct wifi_bss`, the channel from the chanspec.
  Join: `wpaie` (the core's RSN element), `wpa_auth` WPA2-PSK, `wsec` AES (or open), `join` (or `SET_SSID` on
  firmware without it); joined when the link event comes and the flow ring is there. Keys: `wsec_key` (AES-CCM;
  pairwise with the access point's address, group as primary key). The firmware takes a key ahead of frames still
  queued on the flow ring, so a key waits (at most 500 ms) until every handshake frame is reported sent: message 4
  must leave unencrypted.
* **Log lines to look for.** `[bwfm] BCM43602 (14e4:43ba) at ...`, `[bwfm] chip aa52 rev ..., RAM ... KB at
  180000, firmware ... bytes`, `[bwfm] shared structure at ...: version 5|6|7 ... max_rxbufpost ... ring_info_addr
  ... console_addr ...`, `[bwfm] firmware: <version text>`, `[bwfm] ready: interrupt and poll, mac ...`, then `[wifi] bwfm
  ready`. Failures name their step: `did not start within 2000 ms`, `no answer to command N`, `join failed:
  event E, status S, reason R`, `link lost`, `the firmware stopped`.

Not done: the firmware's console is not read; power saving, the 64-bit register layout of newer chips (core
revision 64 and up), more than one flow ring (priorities), and other Broadcom PCIe chips are **Planned**.

## Limits and what is missing

32 scan results; SSIDs up to 32 bytes; passwords of 8 to 63 characters; one adapter. The host-managed scan
hops channels 1 to 13 (asking on 1 to 11, listening only above), 120 ms each; on a host-managed chip a network
whose beacons stop for 8 s is lost (a FullMAC chip reports the loss itself). WPA3 networks are shown but cannot be joined. WPA3, PSK with SHA-256, protected management frames,
HT/VHT/HE rates (host-managed chips run at 54 Mb/s or less), 5 GHz, roaming and power saving are **Planned**.

## Tests

    make -C tests/host OUT=/tmp/wifi /tmp/wifi/wifi_test && /tmp/wifi/wifi_test
    make -C tests/host OUT=/tmp/wifi /tmp/wifi/mt7601u_test && /tmp/wifi/mt7601u_test third_party/firmware/mt7601u.bin
    make -C tests/host OUT=/tmp/wifi /tmp/wifi/bwfm_test && /tmp/wifi/bwfm_test

It checks SHA-1, PBKDF2 and key unwrap against published vectors, message 2 of the handshake against a value
computed with another implementation, then both driver kinds against the simulated access point, the refusals
above and random frames. The access point was written with the core, so the tests do not show that a real one
behaves the same.

`mt7601u_test` checks the driver's pure parts: the firmware header, the eFuse calibration values, the transmit
and command descriptors, the receive descriptors and the replay check.

`bwfm_test` checks the BCM43602 driver's pure parts on a simulated backplane: the enumeration ROM walk (64-bit
addresses, described sizes, a ROM without its end mark), core resets, the RAM size, the NVRAM packing, ring
index arithmetic, every message the driver sends and parses, firmware variables, keys, chanspecs, events and
scan results (with broken lengths). The register sequence of the start and the firmware's answers are not
simulated: they need the MacBook.
