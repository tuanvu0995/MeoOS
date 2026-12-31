/* The station's side of the WPA2-PSK key exchange (IEEE 802.11, 12.7): the 4-way handshake and the group key
 * handshake, with CCMP keys. It only builds and checks EAPOL frames; the caller carries them and installs keys.
 * Frames are EAPOL frames without the Ethernet header. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WPA_FRAME_MAX 256           /* the longest reply wpa_rx() writes */

struct wpa {
    uint8_t  pmk[32], aa[6], spa[6];                    /* access point and own address */
    uint8_t  ap_rsn[128], own_rsn[32];                  /* RSN elements, as in the beacon and as sent */
    uint8_t  ap_rsn_len, own_rsn_len;
    uint8_t  anonce[32], snonce[32];
    uint8_t  kck[16], kek[16], tk[16];                  /* from the latest message 1: not yet proven */
    uint8_t  group_kck[16], group_kek[16];              /* of the completed handshake, for the group key one */
    uint8_t  installed_tk[16], installed_gtk[32];
    uint8_t  replay[8];                                 /* of the latest message with a good MIC */
    bool     have_ptk, have_replay, tk_installed, complete;
    uint8_t  gtk_index_installed;
    void   (*random)(void *arg, uint8_t *out, size_t len);
    void    *arg;
};

/* What the caller has to do, in this order: send 'reply', then install the keys */
struct wpa_result {
    size_t   reply_len;             /* 0: nothing to send */
    bool     set_pairwise, set_group;
    bool     done;                  /* the 4-way handshake has just completed */
    uint8_t  tk[16];
    uint8_t  gtk[16];
    uint8_t  gtk_index;
    uint8_t  gtk_rsc[6];            /* the group key's packet number so far */
};

/* False if the frame is not one to act on: not a key frame, a bad MIC, an old replay counter, or the access
 * point announces other security in the handshake than in its beacon. Keys are never installed twice. */
bool wpa_rx(struct wpa *w, const uint8_t *frame, size_t len, uint8_t reply[WPA_FRAME_MAX], struct wpa_result *res);
