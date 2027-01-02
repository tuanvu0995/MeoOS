/* What a Wi-Fi driver provides to the core (lib/wifi/) and how it reports back. Two kinds of chip:
 *   WIFI_FULLMAC   the chip's firmware joins a network itself; data frames are Ethernet II.
 *   WIFI_HOSTMAC   the chip sends and receives 802.11 frames; authentication and association are the core's.
 * Both leave the WPA2 handshake to the core and encrypt data with the keys it installs (CCMP).
 * One task calls the core for an adapter, and the core calls the driver only from inside those calls; the driver
 * reports back from the same task, never from inside one of its operations. See docs/drivers/wifi.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum wifi_kind { WIFI_FULLMAC, WIFI_HOSTMAC };

/* A network as heard in a beacon or probe response */
struct wifi_bss {
    uint8_t  bssid[6];
    uint16_t freq;                  /* MHz */
    int8_t   rssi;                  /* dBm */
    uint16_t capability;            /* bit 4: privacy */
    const uint8_t *ies;             /* the information elements */
    size_t   ies_len;
};

struct wifi_key {
    bool     group;                 /* false: the pairwise key with the access point */
    uint8_t  index;
    uint8_t  key[16];               /* CCMP */
    uint8_t  rsc[6];                /* group: packet numbers up to this one have been used */
};

struct wifi_driver;

struct wifi_ops {                   /* all return 0, or a negative value */
    /* Optional: power up and load firmware; before any other operation. Sets mac. May take seconds. */
    int (*start)(struct wifi_driver *d);
    /* FULLMAC only: then wifi_scan_result() for each, wifi_scan_done(). A HOSTMAC chip is scanned by the core:
     * set_channel() for each channel, probe requests through tx_mgmt(), the answers through wifi_rx(). */
    int (*scan)(struct wifi_driver *d);
    int (*disconnect)(struct wifi_driver *d);       /* leave the network, forget the keys */
    int (*set_key)(struct wifi_driver *d, const struct wifi_key *k);
    int (*tx)(struct wifi_driver *d, const uint8_t *frame, size_t len);    /* FULLMAC: Ethernet II; HOSTMAC: 802.11 data */
    /* FULLMAC only: join; answered by wifi_connected(). rsn: the element to put in the association request. */
    int (*connect)(struct wifi_driver *d, const uint8_t bssid[6], const uint8_t *ssid, size_t ssid_len,
                   uint16_t freq, const uint8_t *rsn, size_t rsn_len);
    /* HOSTMAC only */
    int (*set_channel)(struct wifi_driver *d, uint16_t freq);
    /* the access point about to be joined: its frames are ours, and the pairwise key will be for it */
    int (*set_bssid)(struct wifi_driver *d, const uint8_t bssid[6]);
    int (*tx_mgmt)(struct wifi_driver *d, const uint8_t *frame, size_t len);
};

struct wifi_driver {
    const struct wifi_ops *ops;
    const char *name;
    enum wifi_kind kind;
    uint8_t mac[6];
    void *priv;
};
