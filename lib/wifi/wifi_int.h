/* State of the Wi-Fi core. */
#pragma once
#include <string.h>
#include "wifi.h"
#include "wpa.h"

#define SCAN_TIMEOUT_MS      15000
#define JOIN_STEP_MS         500        /* authentication and association: per try */
#define JOIN_TRIES           3
#define FULLMAC_TIMEOUT_MS   10000
#define HANDSHAKE_MS         5000
#define SCAN_DWELL_MS        120        /* host-managed scan: per channel */
#define SCAN_LAST_CHANNEL    13
#define SCAN_PROBE_CHANNELS  11         /* asked actively; above, only listened to (not allowed everywhere) */
#define BEACON_LOSS_MS       8000       /* host-managed: no beacon of the access point for this long: gone */
#define FRAME_MAX            1514       /* Ethernet II */
#define ETH_EAPOL            0x888E

enum wifi_state { ST_IDLE, ST_AUTH, ST_ASSOC, ST_JOINING, ST_HANDSHAKE, ST_CONNECTED };

struct bss {
    struct wifi_network net;
    uint8_t rsn[128];
    uint8_t rsn_len;
};

struct wifi_host {
    bool used;
    struct wifi_driver *d;
    struct wifi_config cfg;
    uint32_t now, deadline, scan_deadline;      /* deadline 0: none */
    uint32_t hop_deadline, beacon_deadline;     /* host-managed: next scan channel; link watch */
    unsigned scan_channel;                      /* host-managed: the one listened to, 0: not scanning */
    struct bss bss[WIFI_MAX_BSS];
    unsigned nbss;

    enum wifi_state state;
    struct bss ap;                      /* the one being joined */
    int tries;
    bool answered;                      /* message 2 was sent: silence after it means a wrong password */
    bool keyed;                         /* the pairwise key is in the chip: frames go out protected */
    struct wpa wpa;
    uint16_t seq;
};

/* core.c */
void wifi_fail(struct wifi_host *h, enum wifi_error e);
void wifi_joined(struct wifi_host *h);                  /* associated: handshake next, or done */
void wifi_eapol(struct wifi_host *h, const uint8_t *p, size_t len);
void wifi_left(struct wifi_host *h);                    /* the access point or the chip ended it */
int  wifi_send_frame(struct wifi_host *h, const uint8_t *frame, size_t len);    /* Ethernet II, any state */

/* mlme.c: WIFI_HOSTMAC */
void mlme_join(struct wifi_host *h);                    /* authenticate, or try the current step again */
void mlme_leave(struct wifi_host *h);                   /* tell the access point */
void mlme_rx(struct wifi_host *h, const uint8_t *f, size_t len, int8_t rssi);
void mlme_probe(struct wifi_host *h);                   /* a broadcast probe request */
int  mlme_send(struct wifi_host *h, const uint8_t *frame, size_t len);

static inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
