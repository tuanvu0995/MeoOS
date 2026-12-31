/* Internal to lib/bt/: the state of one host and the calls between its layers.
 * hci.c (commands, events, ACL data, adapter start-up) -> gap.c (scan, connect, bonds) -> l2cap.c ->
 * smp.c (pairing) and gatt.c (HID over GATT), hidmap.c (report descriptors).
 * Up to BT_MAX_LINKS connections, one of them being set up (connecting or securing) at any moment. */
#pragma once
#include <string.h>
#include "bt.h"

#define HCI_CMD_QUEUE       8       /* commands waiting for the controller */
#define HCI_CMD_DATA        65      /* longest parameters the stack itself sends (DHKey) */
#define ACL_QUEUE           12      /* outgoing ACL packets waiting for a buffer */
#define ACL_DATA            80      /* bytes of one outgoing ACL packet's data */
#define L2CAP_RX_MAX        128     /* longest L2CAP PDU accepted (SMP public key is 65) */
#define HID_MAP_MAX         512     /* bytes of a report map that are read */
#define HID_FIELDS_MAX      16
#define HID_REPORTS_MAX     8       /* report characteristics of one device */

#define HCI_TIMEOUT_MS      3000
#define CONNECT_TIMEOUT_MS  10000
#define SMP_TIMEOUT_MS      30000   /* Core Specification: SMP timeout */
#define ATT_TIMEOUT_MS      30000

#define CID_ATT             4
#define CID_LE_SIGNAL       5
#define CID_SMP             6

/* opcodes used by more than one file */
#define OP_DISCONNECT       0x0406
#define OP_LE_SCAN_PARAM    0x200B
#define OP_LE_SCAN_ENABLE   0x200C
#define OP_LE_CREATE_CONN   0x200D
#define OP_LE_CANCEL_CONN   0x200E
#define OP_LE_CONN_UPDATE   0x2013
#define OP_LE_START_ENC     0x2019
#define OP_LE_READ_P256     0x2025
#define OP_LE_DHKEY         0x2026

struct hid_field {
    uint8_t  report_id, kind, size, count;  /* size in bits; count: elements of an array or bit set */
    uint16_t offset;                        /* in bits from the start of the report, without the id */
    uint16_t usage;                         /* first usage of a bit set */
};

struct hid_map {
    struct hid_field f[HID_FIELDS_MAX];
    int n;
};

enum link_state { LINK_IDLE, LINK_CONNECTING, LINK_SECURING, LINK_DISCOVERING, LINK_READY, LINK_CLOSING };

struct smp {
    uint8_t  state;                 /* SMP_* in smp.c, 0 = not pairing */
    bool     sc, mitm;
    uint8_t  preq[7], pres[7];
    uint32_t passkey;
    int      bit;                   /* SC passkey entry: round 0..19 */
    uint8_t  local_random[16], peer_random[16], peer_confirm[16];
    uint8_t  peer_pk[64];
    uint8_t  dhkey[32], mackey[16];
    uint8_t  want_keys;             /* key distribution still expected from the peer */
    bool     got_dhkey, peer_check_pending;
    uint8_t  peer_check[16];
    struct bt_bond bond;
    uint32_t deadline;
};

struct gatt_report { uint16_t value, cccd, ref; uint16_t end; uint8_t id, type; };

struct gatt {
    uint8_t  step;                  /* GATT_* in gatt.c */
    uint16_t svc_start, svc_end, next;
    uint16_t map_handle;
    struct gatt_report rep[HID_REPORTS_MAX];
    int      nrep, cur;
    uint8_t  map[HID_MAP_MAX];
    uint16_t map_len;
    struct hid_map fields;
    uint32_t deadline;
};

struct bt_link {
    struct bt_host *h;
    enum link_state state;
    int      inflight;              /* ACL packets the controller still holds */
    uint16_t handle;
    struct bt_addr addr;            /* as connected to (may be a private address) */
    struct bt_addr identity;
    bool     encrypted;
    bool     authenticated;         /* paired with a passkey (BT_BOND_MITM): its keys are accepted */
    uint32_t deadline;
    uint8_t  rx[L2CAP_RX_MAX + 4];
    uint16_t rx_len, rx_want;
    struct smp smp;
    struct gatt gatt;
};

struct hci_queued_cmd { uint16_t opcode; uint8_t len, data[HCI_CMD_DATA]; };
struct hci_queued_acl { uint16_t len; uint8_t data[4 + ACL_DATA]; };

struct bt_host {
    bool used;
    struct hci_transport *t;
    struct bt_config cfg;
    uint32_t now;

    /* commands */
    struct hci_queued_cmd cmd[HCI_CMD_QUEUE];
    int cmd_head, cmd_count;
    uint16_t cmd_wait;              /* opcode sent and not answered, 0 = none */
    uint32_t cmd_deadline;
    struct hci_cmd vendor_cmd;      /* a vendor setup command that waits for its time */
    uint32_t vendor_due;            /* 0: none waits */

    /* ACL flow control */
    struct hci_queued_acl acl[ACL_QUEUE];
    int acl_head, acl_count, acl_credits;
    uint16_t acl_mtu;

    /* adapter */
    uint8_t init_step;
    bool ready, failed;
    bool has_p256;                  /* the controller can do LE Secure Connections */
    const struct bt_vendor *vendor;
    struct bt_addr own;
    uint8_t own_pk[64];

    /* GAP */
    bool scan_wanted, scanning, pairing_allowed;
    struct bt_link link[BT_MAX_LINKS];
    struct bt_bond bonds[BT_MAX_BONDS];
    int nbonds;
};

static inline uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void reverse(uint8_t *out, const uint8_t *in, int n) { for (int i = 0; i < n; i++) out[i] = in[n - 1 - i]; }
static inline bool expired(uint32_t now, uint32_t deadline) { return deadline && (int32_t)(now - deadline) >= 0; }

void bt_emit(struct bt_host *h, struct bt_event *ev);

/* hci.c */
void hci_start(struct bt_host *h);
void hci_cmd(struct bt_host *h, uint16_t opcode, const void *data, uint8_t len);
void hci_acl_send(struct bt_link *l, uint16_t cid, const void *data, uint16_t len);
void hci_fail(struct bt_host *h);

/* gap.c */
void gap_event(struct bt_host *h, uint8_t code, const uint8_t *p, size_t len);
void gap_update_scan(struct bt_host *h);
void gap_drop_link(struct bt_link *l, uint8_t reason);
void gap_secured(struct bt_link *l);
void gap_reset_links(struct bt_host *h);
struct bt_link *gap_setup_link(struct bt_host *h);      /* the one connecting or securing, or NULL */
struct bt_link *gap_link(struct bt_host *h, uint16_t handle);   /* connected link, or NULL */
const struct bt_bond *gap_find_bond(struct bt_host *h, const struct bt_addr *a);

/* l2cap.c */
void l2cap_acl(struct bt_host *h, uint16_t handle_flags, const uint8_t *p, size_t len);

/* smp.c */
void smp_start(struct bt_link *l);
void smp_rx(struct bt_link *l, const uint8_t *p, size_t len);
void smp_local_pk(struct bt_link *l);
void smp_dhkey(struct bt_link *l, const uint8_t *key_le);
void smp_encrypted(struct bt_link *l, bool ok);
void smp_fail(struct bt_link *l, uint8_t reason);

/* gatt.c */
void gatt_start(struct bt_link *l);
void gatt_rx(struct bt_link *l, const uint8_t *p, size_t len);

/* hidmap.c */
void hid_parse(struct hid_map *m, const uint8_t *d, size_t len);
/* false: the report id is not known to the map */
bool hid_decode(const struct hid_map *m, uint8_t report_id, const uint8_t *d, size_t len, struct bt_input *out);
