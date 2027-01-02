/* The Wi-Fi core: scan, join a WPA2-Personal or open network, carry Ethernet frames. It knows no chip
 * (include/wifi_drv.h). No tasks, locks, timers or allocation: one task owns a host and calls wifi_tick() at
 * least every 100 ms. See docs/drivers/wifi.md. */
#pragma once
#include "wifi_drv.h"

#define WIFI_MAX_HOSTS  1
#define WIFI_MAX_BSS    32
#define WIFI_SSID_MAX   32

enum wifi_security { WIFI_SEC_OPEN, WIFI_SEC_WPA2, WIFI_SEC_UNSUPPORTED, WIFI_SEC_WPA3 };   /* WPA3: SAE only, not joined */

struct wifi_network {
    uint8_t  bssid[6];
    uint8_t  ssid[WIFI_SSID_MAX];
    uint8_t  ssid_len;              /* 0: hidden */
    uint16_t freq;
    int8_t   rssi;
    enum wifi_security security;
};

enum wifi_event_type {
    WIFI_EV_SCAN_DONE,              /* read the results with wifi_network_at() */
    WIFI_EV_CONNECTED,
    WIFI_EV_DISCONNECTED,           /* after WIFI_EV_CONNECTED */
    WIFI_EV_FAILED,                 /* a wifi_connect() did not succeed: error */
};

enum wifi_error {
    WIFI_ERR_NONE,
    WIFI_ERR_NOT_FOUND,             /* no such network in the scan results */
    WIFI_ERR_UNSUPPORTED,           /* WEP, TKIP, WPA3 only, enterprise, protected management required */
    WIFI_ERR_PASSWORD,              /* the access point did not accept the key exchange */
    WIFI_ERR_TIMEOUT,               /* it did not answer */
    WIFI_ERR_REFUSED,               /* it refused us */
    WIFI_ERR_DRIVER,
};

struct wifi_event {
    enum wifi_event_type type;
    enum wifi_error error;
};

struct wifi_config {
    void (*event)(void *arg, const struct wifi_event *e);
    void (*receive)(void *arg, const uint8_t *frame, size_t len);      /* an Ethernet II frame from the network */
    void (*random)(void *arg, uint8_t *out, size_t len);               /* cryptographically secure */
    void *arg;
    uint32_t now_ms;
};

struct wifi_host;

struct wifi_host *wifi_open(struct wifi_driver *d, const struct wifi_config *cfg);
void wifi_close(struct wifi_host *h);
void wifi_tick(struct wifi_host *h, uint32_t now_ms);

/* Requests return 0 when accepted and -1 when they cannot be done now. Results arrive as events. */
/* A host-managed adapter visits channels 1 to 13 (about 1.6 s), away from the access point while connected. */
int  wifi_scan(struct wifi_host *h);
bool wifi_scanning(const struct wifi_host *h);
unsigned wifi_network_count(const struct wifi_host *h);
bool wifi_network_at(const struct wifi_host *h, unsigned i, struct wifi_network *out);
/* Join the strongest access point of this name in the scan results. password: 8 to 63 characters for WPA2,
 * NULL for an open network. */
int  wifi_connect(struct wifi_host *h, const uint8_t *ssid, size_t ssid_len, const char *password);
int  wifi_disconnect(struct wifi_host *h);
int  wifi_send(struct wifi_host *h, const uint8_t *frame, size_t len);     /* Ethernet II, when connected */

/* ---- from the driver ---- */
void wifi_scan_result(struct wifi_host *h, const struct wifi_bss *b);
void wifi_scan_done(struct wifi_host *h);
void wifi_connected(struct wifi_host *h, bool ok);                  /* FULLMAC: answer to connect() */
void wifi_link_lost(struct wifi_host *h);                           /* FULLMAC: the chip left the network */
/* A received frame. FULLMAC: Ethernet II, only what was protected once keys are set. HOSTMAC: an 802.11
 * management or data frame without FCS; a decrypted data frame keeps its Protected bit and loses the CCMP
 * header and MIC, and the driver has checked its packet number. rssi: its signal in dBm (HOSTMAC). */
void wifi_rx(struct wifi_host *h, const uint8_t *frame, size_t len, int8_t rssi);
