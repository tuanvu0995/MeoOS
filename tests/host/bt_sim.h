/* A simulated Bluetooth LE controller with one peripheral behind it (a keyboard or a mouse), as a
 * struct hci_transport. A second peripheral of the other kind can share the controller. send() only queues the answers; sim_pump() delivers them to the host. */
#pragma once
#include "../../lib/bt/bt_int.h"

enum sim_kind { SIM_MOUSE, SIM_KEYBOARD };

struct sim {
    struct hci_transport t;
    struct bt_host *h;
    struct sim *main;               /* the controller's owner, for a second peripheral; else itself */
    uint16_t handle;
    struct sim *other;              /* that second peripheral, or NULL */
    /* how the pair behaves: set before connecting */
    enum sim_kind kind;
    bool sc;                        /* controller and peripheral both do Secure Connections */
    bool private_addr;              /* advertise with a resolvable private address */
    uint8_t key_size;               /* offered in the pairing response */
    bool reflect_key;               /* answer with the host's own public key */
    bool mute;                      /* the controller stops answering */
    bool out_of_reach;              /* a connection is accepted and never completes */
    bool just_works;                /* a keyboard that claims to have neither keys nor display */
    uint32_t typed;                 /* what the user types on the keyboard */
    /* what happened */
    bool advertising_wanted, scanning, connected, encrypted, subscribed, distributed;
    int  pairings;                  /* pairing requests received */
    int  vendor_cmds, resets;       /* vendor commands and HCI resets received */

    struct { uint8_t type; uint16_t len; uint8_t data[300]; } q[64];
    int qhead, qcount;

    /* peripheral pairing state */
    uint8_t preq[7], pres[7], ltk[16], irk[16];
    bool have_ltk;
    uint8_t pk[64], host_pk[64], dhkey[32];
    uint8_t na[16], nb[16], host_confirm[16], mackey[16];
    int bit;
    uint8_t rx[140];
    uint16_t rx_len, rx_want;
};

void sim_init(struct sim *s, enum sim_kind kind, bool sc);
/* 'second' becomes another peripheral of s's controller */
void sim_add(struct sim *s, struct sim *second, enum sim_kind kind);
void sim_pump(struct sim *s);
void sim_advertise(struct sim *s);
void sim_disconnect(struct sim *s);
void sim_input(struct sim *s, const uint8_t *report, size_t len);
void sim_random(void *arg, uint8_t *out, size_t len);
