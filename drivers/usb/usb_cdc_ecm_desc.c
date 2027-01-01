/* The class descriptors of a USB CDC Ethernet adapter (USB CDC 1.2, section 5.2.3; ECM 1.2, section 5.4).
 * A communication interface (class 02, subclass 06) carries functional descriptors (type CS_INTERFACE): the
 * Union one names the data interface (class 0a), the Ethernet Networking one names the string with the MAC
 * address. The data interface has no endpoints in setting 0; another setting, 1 in practice, has the bulk pair. */
#include "usb_cdc_ecm.h"

#define CS_INTERFACE        0x24
#define CDC_UNION           0x06
#define CDC_ETHERNET        0x0F

bool ecm_desc_parse(const uint8_t *cfg, unsigned len, uint8_t comm_if, struct ecm_desc *e)
{
    *e = (struct ecm_desc){ 0 };
    bool has_union = false;
    /* first the functional descriptors, which follow the communication interface */
    int cur = -1;
    for (unsigned o = 0; o + 2 <= len && cfg[o] >= 2 && o + cfg[o] <= len; o += cfg[o]) {
        const uint8_t *p = cfg + o;
        if (p[1] == USB_DT_INTERFACE && p[0] >= 9) cur = p[3] == 0 ? p[2] : -1;
        else if (cur != comm_if || p[1] != CS_INTERFACE || p[0] < 3) continue;
        else if (p[2] == CDC_UNION && p[0] >= 5 && p[3] == comm_if) { e->data_if = p[4]; has_union = true; }
        else if (p[2] == CDC_ETHERNET && p[0] >= 13) {
            e->mac_string = p[3];
            e->max_segment = (uint16_t)(p[8] | p[9] << 8);
        }
    }
    if (!has_union || !e->mac_string) return false;
    /* then the first setting of the data interface that has a bulk IN and a bulk OUT endpoint */
    struct usb_ep_info in = { 0 }, out = { 0 }, *last = NULL;
    int alt = -1;
    for (unsigned o = 0; o + 2 <= len && cfg[o] >= 2 && o + cfg[o] <= len; o += cfg[o]) {
        const uint8_t *p = cfg + o;
        if (p[1] == USB_DT_INTERFACE && p[0] >= 9) {
            if (alt >= 0 && in.addr && out.addr) break;
            alt = p[2] == e->data_if && p[5] == 0x0A ? p[3] : -1;
            in = out = (struct usb_ep_info){ 0 };
            last = NULL;
        } else if (p[1] == USB_DT_ENDPOINT && p[0] >= 7 && alt >= 0) {
            last = NULL;
            if ((p[3] & 3) != USB_EP_BULK) continue;
            last = p[2] & 0x80 ? &in : &out;
            *last = (struct usb_ep_info){ .addr = p[2], .type = USB_EP_BULK, .mps = (uint16_t)(p[4] | p[5] << 8) };
        } else if (p[1] == USB_DT_SS_EP_COMP && p[0] >= 6 && last) {
            last->burst = p[2];
        }
    }
    if (alt < 0 || !in.addr || !out.addr || !(in.mps & 0x7ff) || !(out.mps & 0x7ff)) return false;
    e->data_alt = (uint8_t)alt;
    e->in = in;
    e->out = out;
    return true;
}

static int hex(uint8_t lo, uint8_t hi)
{
    if (hi) return -1;
    if (lo >= '0' && lo <= '9') return lo - '0';
    if (lo >= 'a' && lo <= 'f') return lo - 'a' + 10;
    if (lo >= 'A' && lo <= 'F') return lo - 'A' + 10;
    return -1;
}

bool ecm_mac_parse(const uint8_t *s, unsigned len, uint8_t mac[6])
{
    if (len < 2 + 24 || s[0] < 2 + 24 || s[1] != USB_DT_STRING) return false;
    uint8_t any = 0;
    for (unsigned k = 0; k < 6; k++) {
        int a = hex(s[2 + 4 * k], s[3 + 4 * k]), b = hex(s[4 + 4 * k], s[5 + 4 * k]);
        if (a < 0 || b < 0) return false;
        mac[k] = (uint8_t)(a << 4 | b);
        any |= mac[k];
    }
    return any && !(mac[0] & 1);
}
