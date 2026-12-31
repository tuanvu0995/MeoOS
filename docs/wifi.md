# Wi-Fi

Wi-Fi in c3os: the core in `lib/wifi/` (scanning, joining a WPA2-Personal or open network, carrying Ethernet
frames), the Wi-Fi service that owns the adapter, a driver for the MT7601U USB adapter, the `wifi` command, the
Wi-Fi sign on the bar with its popup, the Wi-Fi tile of Quick controls and the Wi-Fi page of System Settings.

**State: the core, the service and the user interface are tested against simulated adapters and networks. The
MT7601U driver starts the chip (firmware, MAC address, transmit) but receives nothing yet, so no real network
has been joined** ([The MT7601U](#the-mt7601u)).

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
    core -- "wifi_drv.h, FullMAC" --> full["driver: the chip joins by itself"]
    mlme -- "wifi_drv.h, host-managed" --> host["driver: the chip moves 802.11 frames (usb_mt7601u)"]
```

| File | What it is |
|---|---|
| `include/wifi.h` | the interface of the core: requests, events, frames |
| `include/wifi_drv.h` | the interface for drivers |
| `include/wifi_service.h`, `kernel/wifi.c` | the service: what drivers hand over, what the bar reads, the `wifi` command, the system calls |
| `drivers/usb/usb_mt7601u*.c` | the MT7601U driver, a [module](driver-modules.md) |
| `gui/wifi.c` | the sign on the bar, its popup and the Quick controls tile |
| `rust/meokit/src/wifi.rs`, `rust/c3apps/src/apps/prefs/wifi.rs` | the Wi-Fi page of System Settings |
| `tests/host/wifi_test.c`, `tests/host/mt7601u_test.c` | the simulated adapter and access point; the driver's pure parts |

The core has no tasks, locks, timers or allocation. One task owns a host and calls `wifi_tick()` at least every
100 ms, `wifi_rx()` and the other driver reports, and the requests: the service's task. One adapter.

## The service

A driver hands its adapter over with `wifi_service_add()` and its received frames with `wifi_service_rx()` (any
task, a USB completion too: they are queued). The service task starts the adapter, registers it with the network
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

## Limits and what is missing

32 scan results; SSIDs up to 32 bytes; passwords of 8 to 63 characters; one adapter. The host-managed scan
hops channels 1 to 13 (asking on 1 to 11, listening only above), 120 ms each; a network whose beacons stop for
8 s is lost. WPA3 networks are shown but cannot be joined. WPA3, PSK with SHA-256, protected management frames,
HT/VHT/HE rates (host-managed chips run at 54 Mb/s or less), 5 GHz, roaming and power saving are **Planned**.

## Tests

    make -C tests/host OUT=/tmp/wifi /tmp/wifi/wifi_test && /tmp/wifi/wifi_test
    make -C tests/host OUT=/tmp/wifi /tmp/wifi/mt7601u_test && /tmp/wifi/mt7601u_test third_party/firmware/mt7601u.bin

It checks SHA-1, PBKDF2 and key unwrap against published vectors, message 2 of the handshake against a value
computed with another implementation, then both driver kinds against the simulated access point, the refusals
above and random frames. The access point was written with the core, so the tests do not show that a real one
behaves the same.

`mt7601u_test` checks the driver's pure parts: the firmware header, the eFuse calibration values, the transmit
and command descriptors, the receive descriptors and the replay check.
