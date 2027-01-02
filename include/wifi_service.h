/* The Wi-Fi service (kernel/wifi.c): the one owner of a Wi-Fi adapter. A driver hands its adapter over and
 * gives it the frames it receives; the service runs the Wi-Fi core (include/wifi.h) in its own task, adds the
 * adapter to the network as a wl interface, joins the networks the user chose and remembers them. The `wifi`
 * command and System Settings (the C3_wifi_* calls, include/netapi.h) drive it. See docs/drivers/wifi.md. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "netapi.h"
#include "wifi_drv.h"

/* The adapter is ready to be started (ops->start, then the rest). One adapter at a time: false if there is
 * one already. Any task; the USB task with its lock held is fine. */
bool wifi_service_add(struct wifi_driver *d);
/* The adapter is gone: no operation is started on it after this returns, but one that is running may still
 * finish (it fails, the device being gone). Any task, also one that holds a lock the driver's operations take. */
void wifi_service_remove(struct wifi_driver *d);
/* A received frame for wifi_rx() (include/wifi.h), copied into a queue; dropped when that is full. Any task,
 * also a USB completion. */
void wifi_service_rx(struct wifi_driver *d, const uint8_t *frame, size_t len, int8_t rssi);
/* What a full-MAC adapter (WIFI_FULLMAC) tells about its scans and its link: the service's task makes the call
 * of include/wifi.h for it, so that the driver never calls the core from inside one of its operations. Queued in
 * order with the frames: false when the queue is full (the driver tells again later) or the adapter is not the
 * service's. bss only for WIFI_REPORT_BSS; its elements (at most 1600 bytes) are copied. Any task. */
enum wifi_report {
    WIFI_REPORT_BSS = 1,        /* wifi_scan_result() */
    WIFI_REPORT_SCAN_DONE,      /* wifi_scan_done() */
    WIFI_REPORT_JOINED,         /* wifi_connected(true): the answer to connect() */
    WIFI_REPORT_JOIN_FAILED,    /* wifi_connected(false) */
    WIFI_REPORT_LINK_LOST,      /* wifi_link_lost() */
};
bool wifi_service_report(struct wifi_driver *d, enum wifi_report what, const struct wifi_bss *bss);

/* For the bar (gui/wifi.c), which must not wait: what the service showed at the end of its last round, and
 * requests it carries out in the next one. */
enum { WIFI_ASK_SCAN = 1, WIFI_ASK_JOIN, WIFI_ASK_LEAVE, WIFI_ASK_FORGET };
bool wifi_service_present(void);       /* an adapter was added */
/* The status and up to max networks, strongest first: the number filled. *version moves when any of it changes. */
unsigned wifi_service_view(struct c3_wifi_status *status, struct c3_wifi_network *list, unsigned max, unsigned *version);
/* password: "" for the remembered one or an open network. A newer request replaces one not yet carried out. */
void wifi_service_ask(int what, const uint8_t *ssid, size_t len, const char *password);

/* the calls of System Settings: in the system call table at 0x1150-0x1155 */
#define C3_wifi_status  0x1150      /* (struct c3_wifi_status *) */
#define C3_wifi_scan    0x1151      /* () */
#define C3_wifi_list    0x1152      /* (struct c3_wifi_network *, max): the number filled */
#define C3_wifi_join    0x1153      /* (const struct c3_wifi_join *) */
#define C3_wifi_leave   0x1154      /* () */
#define C3_wifi_forget  0x1155      /* (const uint8_t *ssid, len) */
