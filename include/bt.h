/* The Bluetooth host stack (lib/bt/): Low Energy keyboards and mice.
 *
 * The stack has no tasks, locks, timers or allocation of its own. One task owns a host and makes every call:
 * bt_host_rx() for each packet of the transport, bt_host_tick() when a
 * protocol timeout is due (bt_host_wait_ms()) and before a request, and the requests below. Events are delivered from inside those calls; a listener may call the request functions, but not
 * bt_host_close(). See docs/drivers/bluetooth.md. */
#pragma once
#include "bt_hci.h"

#define BT_MAX_HOSTS  1             /* adapters in use at the same time */
#define BT_MAX_BONDS  8             /* paired devices */
#define BT_MAX_LINKS  4             /* devices connected at the same time */
#define BT_NAME_MAX   31            /* bytes of a device name, without the terminating 0 */

struct bt_addr {
    uint8_t type;                   /* 0 public, 1 random */
    uint8_t b[6];                   /* least significant byte first, as on the wire */
};

/* Keys of one paired device. The caller stores it as secret data (mode 0600) and gives it back with
 * bt_bond_add() after a restart. Plain bytes without padding surprises: safe to write as it is. */
struct bt_bond {
    struct bt_addr addr;            /* identity address */
    uint8_t  flags;                 /* BT_BOND_* */
    uint8_t  ltk[16];
    uint8_t  irk[16];               /* resolves the device's private addresses */
    uint8_t  rand[8];
    uint16_t ediv;
};
#define BT_BOND_HAS_IRK   1
#define BT_BOND_SC        2         /* LE Secure Connections */
#define BT_BOND_MITM      4         /* protected by a passkey */

/* One input report of a connected keyboard or mouse */
struct bt_input {
    uint8_t kind;                   /* BT_INPUT_* */
    uint8_t modifiers;              /* keyboard: HID modifier bits, as in a USB boot report */
    uint8_t keys[6];                /* keyboard: HID usage ids of the keys held down, 0 = none */
    uint8_t buttons;                /* mouse: bit 0 left, 1 right, 2 middle */
    int16_t dx, dy, wheel;          /* mouse: relative movement */
};
#define BT_INPUT_KEYBOARD 1
#define BT_INPUT_MOUSE    2

enum bt_event_type {
    BT_EV_READY,                    /* the adapter is initialised */
    BT_EV_FAILED,                   /* the adapter does not answer or cannot be used */
    BT_EV_FOUND,                    /* scanning: addr, rssi, name, appearance */
    BT_EV_CONNECTED,                /* encrypted and ready for use */
    BT_EV_DISCONNECTED,             /* reason: HCI error code */
    BT_EV_PASSKEY,                  /* show 'passkey'; the user types it on the keyboard */
    BT_EV_BONDED,                   /* bond: store it */
    BT_EV_PAIR_FAILED,              /* reason: SMP reason code */
    BT_EV_INPUT,                    /* input */
};

struct bt_event {
    enum bt_event_type type;
    struct bt_addr addr;
    int8_t   rssi;
    uint8_t  reason;
    uint16_t appearance;
    uint32_t passkey;
    char     name[BT_NAME_MAX + 1];
    const struct bt_bond  *bond;    /* BT_EV_BONDED, valid during the call */
    const struct bt_input *input;   /* BT_EV_INPUT, valid during the call */
};

struct bt_config {
    void (*event)(void *arg, const struct bt_event *ev);
    void (*random)(void *arg, uint8_t *out, size_t len);    /* cryptographically secure */
    void *arg;
    uint32_t now_ms;                /* the clock of bt_host_tick() at the time of opening */
    const struct bt_vendor *const *vendors;                 /* may be NULL */
    int nvendors;
};

struct bt_host;

/* Start using an adapter. Ends with BT_EV_READY or BT_EV_FAILED. NULL: no free host. */
struct bt_host *bt_host_open(struct hci_transport *t, const struct bt_config *cfg);
void bt_host_close(struct bt_host *h);      /* forgets bonds and keys held in memory; sends nothing */

void bt_host_rx(struct bt_host *h, uint8_t type, const uint8_t *data, size_t len);
void bt_host_tick(struct bt_host *h, uint32_t now_ms);      /* runs the protocol timeouts */
/* Milliseconds until bt_host_tick() has something to do, at least 1; 0: no timeout is running, only a packet
 * or a request can change that. Ask again after every call into the host. */
uint32_t bt_host_wait_ms(const struct bt_host *h, uint32_t now_ms);

/* Requests return 0 when accepted and -1 when they cannot be done now. Results arrive as events. */
int bt_scan(struct bt_host *h, bool on);                    /* report every device that advertises */
int bt_connect(struct bt_host *h, const struct bt_addr *a); /* connect, and pair if there is no bond */
int bt_disconnect(struct bt_host *h, const struct bt_addr *a);
int bt_bond_add(struct bt_host *h, const struct bt_bond *b);
int bt_forget(struct bt_host *h, const struct bt_addr *a);  /* removes the bond, disconnects */
