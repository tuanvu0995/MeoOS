/* What a Bluetooth driver provides to the host stack (lib/bt/): a transport that moves HCI packets, and
 * optionally a vendor setup that runs before the stack starts (firmware patches). A standard adapter needs
 * no vendor setup. See docs/drivers/bluetooth.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* HCI packet types (the H4 indicator values) */
#define HCI_PKT_COMMAND  1
#define HCI_PKT_ACL      2
#define HCI_PKT_EVENT    4

struct hci_transport;

struct hci_transport_ops {
    /* Send one command or ACL packet, without the type byte. The buffer is only valid during the call.
     * May wait for the bus, must not call back into the stack. Returns 0, or a negative value if dropped. */
    int (*send)(struct hci_transport *t, uint8_t type, const uint8_t *data, size_t len);
};

struct hci_transport {
    const struct hci_transport_ops *ops;
    const char *name;               /* short, for messages: "usb" */
    uint16_t vendor, product;       /* bus identifiers, matched against struct bt_vendor */
    void *priv;                     /* for the driver */
    void *vendor_data;              /* for the struct bt_vendor that matches, may be NULL */
};

/* One command of a vendor setup */
struct hci_cmd {
    uint16_t opcode;
    uint8_t  len;
    uint8_t  data[255];
    uint16_t wait_ms;               /* send it only after this long; 0: at once */
};

/* Chip-specific start-up, run after HCI reset and before anything else. The stack calls next() for one
 * command at a time and passes the return parameters of the previous one (NULL, 0 the first time). */
struct bt_vendor {
    const char *name;
    bool (*match)(uint16_t vendor, uint16_t product);
    /* 1: *cmd is filled, send it. 0: setup is complete. Negative: give up on this adapter. */
    int  (*next)(struct hci_transport *t, const uint8_t *ret, size_t ret_len, struct hci_cmd *cmd);
};
