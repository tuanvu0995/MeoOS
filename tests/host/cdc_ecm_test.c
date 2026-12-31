/* The descriptor side of the USB CDC Ethernet driver (drivers/usb/usb_cdc_ecm_desc.c): the Union and Ethernet
 * Networking functional descriptors, the setting of the data interface with the bulk pair, the MAC string. */
#include "test.h"
#include "usb_cdc_ecm.h"
#include <string.h>

/* A configuration as QEMU's usb-net offers it (configuration 1), with a SuperSpeed companion added to the bulk IN
 * endpoint: communication interface 0 with its notification endpoint, data interface 1 without endpoints in
 * setting 0 and with the bulk pair in setting 1. */
static const uint8_t ecm_cfg[] = {
    9, 2, 80, 0, 2, 1, 0, 0xc0, 0x32,
    9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,             /* communication interface */
    5, 0x24, 0x00, 0x10, 0x01,                      /* header */
    5, 0x24, 0x06, 0, 1,                            /* union: master 0, slave 1 */
    13, 0x24, 0x0f, 3, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,     /* Ethernet: MAC string 3, 1514 bytes */
    7, 5, 0x81, 3, 16, 0, 9,                        /* notification, interrupt IN */
    9, 4, 1, 0, 0, 0x0a, 0, 0, 0,                   /* data interface, setting 0: no endpoints */
    9, 4, 1, 1, 2, 0x0a, 0, 0, 0,                   /* setting 1 */
    7, 5, 0x82, 2, 0x00, 0x02, 0,                   /* bulk IN, 512 */
    6, 0x30, 3, 0, 0, 0,                            /* SuperSpeed companion: burst 3 */
    7, 5, 0x02, 2, 0x00, 0x02, 0,                   /* bulk OUT, 512 */
};

static uint8_t cfg[256];

static unsigned copy(void)
{
    memcpy(cfg, ecm_cfg, sizeof(ecm_cfg));
    return sizeof(ecm_cfg);
}

static void descriptors(void)
{
    struct ecm_desc e;
    SECTION("descriptors");
    unsigned n = copy();
    CHECK(ecm_desc_parse(cfg, n, 0, &e));
    CHECK(e.data_if == 1 && e.data_alt == 1 && e.mac_string == 3 && e.max_segment == 1514);
    CHECK(e.in.addr == 0x82 && e.in.type == USB_EP_BULK && e.in.mps == 512 && e.in.burst == 3);
    CHECK(e.out.addr == 0x02 && e.out.type == USB_EP_BULK && e.out.mps == 512 && e.out.burst == 0);
    CHECK(!ecm_desc_parse(cfg, n, 1, &e));          /* not a communication interface with a union */
    CHECK(!ecm_desc_parse(cfg, n - 7, 0, &e));      /* cut before the OUT endpoint */
    CHECK(!ecm_desc_parse(cfg, 9 + 9 + 5, 0, &e));  /* no union */

    SECTION("descriptors: union");
    n = copy();
    cfg[9 + 9 + 5 + 3] = 2;                         /* union of another master */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    n = copy();
    cfg[9 + 9 + 5 + 4] = 4;                         /* names an interface that is not there */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    n = copy();
    cfg[9 + 9 + 5 + 1] = 0x21;                      /* not class-specific */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));

    SECTION("descriptors: Ethernet");
    n = copy();
    cfg[9 + 9 + 5 + 5 + 2] = 0x0e;                  /* another functional descriptor */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    n = copy();
    cfg[9 + 9 + 5 + 5 + 3] = 0;                     /* no MAC string */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));

    SECTION("descriptors: data interface");
    n = copy();
    cfg[9 + 9 + 5 + 5 + 13 + 7 + 9 + 5] = 0xff;     /* setting 1 is not of the data class */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    n = copy();
    cfg[n - 7 + 3] = 3;                             /* OUT is an interrupt endpoint */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    n = copy();
    cfg[n - 7 + 4] = 0;                             /* OUT of packet size 0 */
    cfg[n - 7 + 5] = 0;
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    /* setting 1 without the pair, setting 2 with it */
    static const uint8_t alt2[] = {
        9, 4, 1, 2, 2, 0x0a, 0, 0, 0,
        7, 5, 0x83, 2, 0x40, 0, 0,
        7, 5, 0x04, 2, 0x40, 0, 0,
    };
    n = copy();
    cfg[n - 7 + 3] = 3;
    memcpy(cfg + n, alt2, sizeof(alt2));
    CHECK(ecm_desc_parse(cfg, n + sizeof(alt2), 0, &e));
    CHECK(e.data_alt == 2 && e.in.addr == 0x83 && e.out.addr == 0x04 && e.in.mps == 64 && e.in.burst == 0);

    SECTION("descriptors: malformed");
    n = copy();
    cfg[9 + 9] = 0;                                 /* a descriptor of length 0 ends the walk */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
    n = copy();
    cfg[9 + 9 + 5 + 5] = 200;                       /* runs past the end */
    CHECK(!ecm_desc_parse(cfg, n, 0, &e));
}

static unsigned mac_string(uint8_t *s, const char *hex)
{
    unsigned n = (unsigned)strlen(hex);
    s[0] = (uint8_t)(2 + 2 * n);
    s[1] = USB_DT_STRING;
    for (unsigned k = 0; k < n; k++) { s[2 + 2 * k] = (uint8_t)hex[k]; s[3 + 2 * k] = 0; }
    return 2 + 2 * n;
}

static void mac(void)
{
    uint8_t s[64], m[6];
    SECTION("MAC string");
    unsigned n = mac_string(s, "40A5ef0102aB");
    CHECK(ecm_mac_parse(s, n, m));
    CHECK(m[0] == 0x40 && m[1] == 0xa5 && m[2] == 0xef && m[3] == 0x01 && m[4] == 0x02 && m[5] == 0xab);
    CHECK(!ecm_mac_parse(s, n - 2, m));             /* short */
    s[1] = 2;
    CHECK(!ecm_mac_parse(s, n, m));                 /* not a string descriptor */
    n = mac_string(s, "40A5EF0102AG");
    CHECK(!ecm_mac_parse(s, n, m));
    n = mac_string(s, "40A5EF0102AB");
    s[3] = 0x01;                                    /* a character outside Latin-1 */
    CHECK(!ecm_mac_parse(s, n, m));
    n = mac_string(s, "000000000000");
    CHECK(!ecm_mac_parse(s, n, m));
    n = mac_string(s, "01005E000001");              /* a group address */
    CHECK(!ecm_mac_parse(s, n, m));
    n = mac_string(s, "525400123456FF");            /* longer than needed: the first twelve digits */
    CHECK(ecm_mac_parse(s, n, m) && m[0] == 0x52 && m[5] == 0x56);
}

int main(void)
{
    descriptors();
    mac();
    return test_end("cdc_ecm_test");
}
