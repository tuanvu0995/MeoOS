# Wi-Fi and Bluetooth design

One core per radio, written once and knowing nothing about chips; a new chip is a new driver. Built so far: the
Bluetooth core and its USB transport, not yet run on hardware ([bluetooth.md](bluetooth.md)), and the Wi-Fi core, against a simulation only ([wifi.md](wifi.md)). Everything else here is **Planned**.

## Layers

```mermaid
flowchart TB
    ui["Settings page, menu bar"] --> wm["Wi-Fi manager: networks, passwords"]
    ui --> bm["Bluetooth manager: pairing, bonds"]
    wm --> wc["Wi-Fi core: WPA, 802.11 management"]
    bm --> bc["Bluetooth core: lib/bt/"]
    wc --> full["FullMAC driver"]
    wc --> host["host-managed driver"]
    bc --> tr["HCI transport: USB, later UART"]
    bc --> vs["vendor setup, per chip"]
```

Only the bottom layer knows a chip. Each driver declares a name, its PCI or USB ids and a start function; the
core matches devices to drivers, and several devices can exist at once.

## Wi-Fi drivers

A driver is one of two kinds.

| | FullMAC | Host-managed |
|---|---|---|
| Driver provides | scan, connect, disconnect, packets | scan, channel change, 802.11 frames, keys |
| Core does | stores passwords, WPA handshake if the chip does not | all authentication, association and WPA |
| Examples | Broadcom BCM43602, BCM4350 | Intel AX200, AX210, most USB adapters |

The network side of a connected adapter is `include/netdev.h`.

## Bluetooth drivers

The transport only moves HCI packets and is the same for any standard adapter. Vendor setup runs when the ids
match and loads the vendor's firmware. Both interfaces are in `include/bt_hci.h`.

Keys are accepted only from a keyboard paired with a passkey (MITM protection). "Just works" devices can move
the pointer and click but not type.

Vendor firmware is never part of the source tree; the user puts it on the data partition.

## Own code and ported code

The framework, the Bluetooth core, the WPA2 handshake and the 802.11 station code are written here. WPA3 and
the Intel driver would be ported from permissively licensed code (check each file's licence before taking it).
Nothing is copied from Linux. A large ported driver is optional and stays out of the core.

## Order of work

1. Common framework with fake drivers, tested on the development machine.
2. Bluetooth core against a simulated controller: keyboard and mouse first, audio later. **Done.**
3. USB transport (**written**), then a test with a real adapter.
4. Settings page and menu bar.
5. Wi-Fi core with one fake driver of each kind. **Done** ([wifi.md](wifi.md)).
6. A real Wi-Fi driver, once the hardware is chosen.
