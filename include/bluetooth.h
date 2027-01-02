/* The system's Bluetooth service (kernel/bluetooth.c), as drivers see it. A driver that found an adapter adds its
 * transport and hands over what the adapter sends. All three calls only queue: they may be made with the
 * driver's own locks held and never call the driver back. See docs/drivers/bluetooth.md. */
#pragma once
#include "bt_hci.h"

/* t must stay valid for ever (a static): send() is called from the Bluetooth task, also shortly after
 * bluetooth_remove(), and must then fail. One adapter at a time: false if there already is one. */
bool bluetooth_add(struct hci_transport *t);
void bluetooth_remove(struct hci_transport *t);
/* One whole HCI event or ACL packet (type HCI_PKT_*). Dropped if the queue is full. */
void bluetooth_rx(struct hci_transport *t, uint8_t type, const uint8_t *data, size_t len);
