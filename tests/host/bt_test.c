/* The Bluetooth host stack (lib/bt/) against the simulated controller of bt_sim.c */
#include <stdlib.h>
#include "test.h"
#include "bt_sim.h"
#include "bt_bcm.h"

static struct {
    int count[16];
    struct bt_event last;
    struct bt_bond bond;
    struct bt_input input;
    struct bt_addr found;
    char name[32];
} seen;
static struct sim sim;
static bool wrong_passkey;

static void on_event(void *arg, const struct bt_event *ev)
{
    (void)arg;
    seen.count[ev->type]++;
    seen.last = *ev;
    if (ev->type == BT_EV_FOUND) { seen.found = ev->addr; snprintf(seen.name, sizeof seen.name, "%s", ev->name); }
    if (ev->type == BT_EV_BONDED) seen.bond = *ev->bond;
    if (ev->type == BT_EV_INPUT) seen.input = *ev->input;
    if (ev->type == BT_EV_PASSKEY) sim.typed = wrong_passkey ? ev->passkey ^ 1 : ev->passkey;
}

static const struct bt_config config = { .event = on_event, .random = sim_random };

static struct bt_host *start(enum sim_kind kind, bool sc)
{
    memset(&seen, 0, sizeof seen);
    wrong_passkey = false;
    sim_init(&sim, kind, sc);
    sim.h = bt_host_open(&sim.t, &config);
    sim_pump(&sim);
    return sim.h;
}

static void connect_new(struct bt_host *h)
{
    CHECK(bt_scan(h, true) == 0);
    sim_pump(&sim);
    sim_advertise(&sim);
    CHECK(seen.count[BT_EV_FOUND] == 1);
    CHECK(bt_scan(h, false) == 0);
    CHECK(bt_connect(h, &seen.found) == 0);
    sim_pump(&sim);
}

static const uint8_t mouse_report[]    = { 0x01, 0x05, 0xF0, 0xFF, 0xFF };    /* left, dx 5, dy -1, wheel -1 */
static const uint8_t keyboard_report[] = { 0x02, 0, 0x04, 0x05, 0, 0, 0, 0 }; /* shift, a, b */

static void check_input(enum sim_kind kind)
{
    if (kind == SIM_MOUSE) {
        sim_input(&sim, mouse_report, sizeof mouse_report);
        CHECK(seen.input.kind == BT_INPUT_MOUSE && seen.input.buttons == 1);
        CHECK(seen.input.dx == 5 && seen.input.dy == -1 && seen.input.wheel == -1);
    } else {
        sim_input(&sim, keyboard_report, sizeof keyboard_report);
        CHECK(seen.input.kind == BT_INPUT_KEYBOARD && seen.input.modifiers == 2);
        CHECK(seen.input.keys[0] == 4 && seen.input.keys[1] == 5 && seen.input.keys[2] == 0);
    }
}

static void pair_use_reconnect(enum sim_kind kind, bool sc, bool private_addr)
{
    printf("- %s, %s%s\n", kind == SIM_MOUSE ? "mouse" : "keyboard", sc ? "secure connections" : "legacy pairing",
           private_addr ? ", private address" : "");
    struct bt_host *h = start(kind, sc);
    CHECK(seen.count[BT_EV_READY] == 1);
    connect_new(h);
    CHECK(!strcmp(seen.name, kind == SIM_MOUSE ? "Sim Mouse" : "Sim Keys"));
    CHECK(seen.count[BT_EV_PASSKEY] == (kind == SIM_KEYBOARD));
    CHECK(seen.count[BT_EV_PAIR_FAILED] == 0);
    CHECK(seen.count[BT_EV_BONDED] == 1);
    CHECK(seen.count[BT_EV_CONNECTED] == 1);
    CHECK(sim.encrypted && sim.subscribed);
    CHECK(!!(seen.bond.flags & BT_BOND_SC) == sc);
    CHECK(!!(seen.bond.flags & BT_BOND_MITM) == (kind == SIM_KEYBOARD));
    CHECK(seen.bond.flags & BT_BOND_HAS_IRK);
    check_input(kind);

    /* after a restart: the stored bond is enough */
    struct bt_bond bond = seen.bond;
    bt_host_close(h);
    sim.connected = sim.encrypted = sim.subscribed = false;
    sim.private_addr = private_addr;
    memset(&seen, 0, sizeof seen);
    sim.h = h = bt_host_open(&sim.t, &config);
    sim_pump(&sim);
    CHECK(bt_bond_add(h, &bond) == 0);
    sim_pump(&sim);
    CHECK(sim.scanning);
    sim_advertise(&sim);
    CHECK(sim.pairings == 1);
    CHECK(seen.count[BT_EV_CONNECTED] == 1);
    CHECK(seen.count[BT_EV_FOUND] == 0);            /* nobody asked for a scan */
    check_input(kind);

    sim_disconnect(&sim);
    sim_pump(&sim);
    CHECK(seen.count[BT_EV_DISCONNECTED] == 1);
    CHECK(sim.scanning);                            /* waiting for it to come back */
    CHECK(bt_forget(h, &bond.addr) == 0);
    sim_pump(&sim);
    CHECK(!sim.scanning);
    bt_host_close(h);
}

/* A keyboard that pairs "just works" is connected, but what it types is dropped */
static void unauthenticated_keyboard(bool sc)
{
    SECTION("keys of a just-works device");
    struct bt_host *h = start(SIM_KEYBOARD, sc);
    sim.just_works = true;
    connect_new(h);
    CHECK(seen.count[BT_EV_PASSKEY] == 0 && seen.count[BT_EV_CONNECTED] == 1);
    CHECK(!(seen.bond.flags & BT_BOND_MITM));
    sim_input(&sim, keyboard_report, sizeof keyboard_report);
    CHECK(seen.count[BT_EV_INPUT] == 0);

    struct bt_bond bond = seen.bond;
    sim_disconnect(&sim);
    sim_pump(&sim);
    sim_advertise(&sim);                            /* reconnects with the bond */
    CHECK(sim.pairings == 1 && seen.count[BT_EV_CONNECTED] == 2);
    sim_input(&sim, keyboard_report, sizeof keyboard_report);
    CHECK(seen.count[BT_EV_INPUT] == 0);
    CHECK(bt_forget(h, &bond.addr) == 0);
    bt_host_close(h);
}

static void keyboard_and_mouse(void)
{
    static struct sim mouse;
    SECTION("keyboard and mouse at the same time");
    struct bt_host *h = start(SIM_KEYBOARD, true);
    sim_add(&sim, &mouse, SIM_MOUSE);
    mouse.h = h;
    connect_new(h);
    struct bt_addr keys = seen.found;
    CHECK(bt_connect(h, &keys) == -1);              /* already connected */
    CHECK(bt_scan(h, true) == 0);
    sim_pump(&sim);
    sim_advertise(&mouse);
    struct bt_addr rat = seen.found;
    CHECK(bt_scan(h, false) == 0);
    CHECK(bt_connect(h, &rat) == 0);
    sim_pump(&sim);
    CHECK(seen.count[BT_EV_CONNECTED] == 2);
    check_input(SIM_KEYBOARD);
    sim_input(&mouse, mouse_report, sizeof mouse_report);
    CHECK(seen.input.kind == BT_INPUT_MOUSE && seen.input.dx == 5);
    CHECK(!sim.main->scanning);                     /* every bonded device is here */

    CHECK(bt_disconnect(h, &keys) == 0);
    sim_pump(&sim);
    CHECK(seen.count[BT_EV_DISCONNECTED] == 1 && !sim.connected && mouse.connected);
    CHECK(sim.scanning);
    sim_input(&mouse, mouse_report, sizeof mouse_report);
    CHECK(seen.input.kind == BT_INPUT_MOUSE);       /* the mouse is not disturbed */
    bt_host_close(h);
}

/* a .hcd file of two records: write RAM, launch RAM */
static const uint8_t hcd[] = { 0x4C, 0xFC, 5, 0, 0, 0x21, 0, 0xAA, 0x4E, 0xFC, 4, 0xFF, 0xFF, 0xFF, 0xFF };

static void vendor_setup(void)
{
    static const struct bt_vendor *const vendors[] = { &bt_bcm_vendor };
    static struct bt_bcm bcm;
    struct bt_config cfg = config;
    cfg.vendors = vendors;
    cfg.nvendors = 1;
    cfg.now_ms = 500000;                            /* a machine that has been up for a while */
    SECTION("Broadcom firmware patch");

    /* Broadcom's own adapters and Apple's (05ac:828f in a PC: a Broadcom chip under Apple's vendor number) */
    static const uint16_t makers[] = { BT_BCM_VENDOR_ID, 0x05ac };
    struct bt_host *h;
    for (unsigned m = 0; m < sizeof makers / sizeof makers[0]; m++) {
        memset(&seen, 0, sizeof seen);
        sim_init(&sim, SIM_MOUSE, false);
        sim.t.vendor = makers[m];
        bcm = (struct bt_bcm){ .fw = hcd, .len = sizeof hcd };
        sim.t.vendor_data = &bcm;
        h = sim.h = bt_host_open(&sim.t, &cfg);
        sim_pump(&sim);
        /* woken only when the host asks for it, as the service task is: the patch's delays still pass */
        uint32_t now = cfg.now_ms, wait;
        for (int i = 0; i < 10 && (wait = bt_host_wait_ms(h, now)); i++) {
            bt_host_tick(h, now += wait);
            sim_pump(&sim);
        }
        CHECK(seen.count[BT_EV_READY] == 1 && seen.count[BT_EV_FAILED] == 0);
        CHECK(bcm.off == sizeof hcd);
        CHECK(sim.vendor_cmds == 3 && sim.resets == 2);    /* minidriver and two records; reset again at the end */
        CHECK(bcm.patched && bcm.hci_ver == 6 && bcm.hci_rev == 0x1000 && bcm.subver == 0x2105 && !strcmp(bcm.name, "Sim BT"));
        bt_host_close(h);
    }

    SECTION("Broadcom without a patch: what the adapter says about itself");
    memset(&seen, 0, sizeof seen);
    sim_init(&sim, SIM_MOUSE, false);
    sim.t.vendor = 0x05ac;
    sim.t.product = 0x8290;
    bcm = (struct bt_bcm){ 0 };
    sim.t.vendor_data = &bcm;
    h = sim.h = bt_host_open(&sim.t, &cfg);
    sim_pump(&sim);
    CHECK(seen.count[BT_EV_READY] == 1 && sim.vendor_cmds == 0 && sim.resets == 1 && !bcm.patched);
    CHECK(bcm.subver == 0x2105 && !strcmp(bt_bcm_chip(bcm.subver), "BCM20703A1") && !strcmp(bcm.name, "Sim BT"));
    CHECK(!bt_bcm_chip(0x1234));
    bt_host_close(h);

    SECTION("which patch file is this adapter's");
    CHECK(bt_bcm_fw_file("BCM20703A1-05ac-8290.hcd", 0x05ac, 0x8290) == 2);
    CHECK(bt_bcm_fw_file("BCM20703A1-05AC-8290.HCD", 0x05ac, 0x8290) == 2);
    CHECK(bt_bcm_fw_file("BCM-05ac-8290.hcd", 0x05ac, 0x8290) == 1);
    CHECK(bt_bcm_fw_file("BCM20702A1-0a5c-21e8.hcd", 0x05ac, 0x8290) == 0);
    CHECK(bt_bcm_fw_file("BCM20703A1-05ac-8290.hcd.bak", 0x05ac, 0x8290) == 0);
    CHECK(bt_bcm_fw_file("-05ac-8290.hcd", 0x05ac, 0x8290) == 0);
    CHECK(bt_bcm_fw_file("05ac-8290.hcd", 0x05ac, 0x8290) == 0);

    /* a truncated file is not sent at all */
    memset(&seen, 0, sizeof seen);
    sim_init(&sim, SIM_MOUSE, false);
    sim.t.vendor = BT_BCM_VENDOR_ID;
    bcm = (struct bt_bcm){ .fw = hcd, .len = sizeof hcd - 1 };
    sim.t.vendor_data = &bcm;
    h = sim.h = bt_host_open(&sim.t, &cfg);
    sim_pump(&sim);
    CHECK(seen.count[BT_EV_READY] == 1 && sim.vendor_cmds == 0);
    bt_host_close(h);

    /* nor is one with a command that no patch is made of, even after good records */
    static const uint8_t other[] = { 0x4C, 0xFC, 5, 0, 0, 0x21, 0, 0xAA, 0x01, 0xFC, 0, 0x4E, 0xFC, 4, 0xFF, 0xFF, 0xFF, 0xFF };
    memset(&seen, 0, sizeof seen);
    sim_init(&sim, SIM_MOUSE, false);
    sim.t.vendor = BT_BCM_VENDOR_ID;
    bcm = (struct bt_bcm){ .fw = other, .len = sizeof other };
    sim.t.vendor_data = &bcm;
    h = sim.h = bt_host_open(&sim.t, &cfg);
    sim_pump(&sim);
    CHECK(seen.count[BT_EV_READY] == 1 && sim.vendor_cmds == 0 && sim.resets == 1);
    bt_host_close(h);
}

static void failures(void)
{
    for (int sc = 0; sc < 2; sc++) {
        SECTION("wrong passkey");
        struct bt_host *h = start(SIM_KEYBOARD, sc);
        wrong_passkey = true;
        connect_new(h);
        CHECK(seen.count[BT_EV_PAIR_FAILED] == 1 && seen.count[BT_EV_BONDED] == 0);
        CHECK(seen.count[BT_EV_CONNECTED] == 0 && !sim.connected);
        bt_host_close(h);
    }
    SECTION("short key refused");
    struct bt_host *h = start(SIM_MOUSE, true);
    sim.key_size = 7;
    connect_new(h);
    CHECK(seen.count[BT_EV_PAIR_FAILED] == 1 && !sim.connected);
    bt_host_close(h);

    SECTION("own public key played back");
    h = start(SIM_MOUSE, true);
    sim.reflect_key = true;
    connect_new(h);
    CHECK(seen.count[BT_EV_PAIR_FAILED] == 1 && !sim.connected);
    bt_host_close(h);

    SECTION("a bonded address with another key is not paired again");
    h = start(SIM_MOUSE, true);
    connect_new(h);
    sim_disconnect(&sim);
    sim_pump(&sim);
    sim.ltk[0] ^= 1;
    sim_advertise(&sim);
    CHECK(sim.pairings == 1 && !sim.connected);
    CHECK(seen.count[BT_EV_CONNECTED] == 1);        /* only the first time */
    bt_host_close(h);

    SECTION("controller stops answering");
    h = start(SIM_MOUSE, true);
    sim.mute = true;
    bt_scan(h, true);
    bt_host_tick(h, 10000);
    CHECK(seen.count[BT_EV_FAILED] == 1);
    CHECK(bt_scan(h, true) == -1);
    bt_host_close(h);
}

/* How long the service may sleep: until the next timeout, or for good when none is running */
static void sleep_time(void)
{
    SECTION("time to the next timeout");
    struct bt_host *h = start(SIM_MOUSE, true);
    CHECK(bt_host_wait_ms(h, 0) == 0);              /* ready and idle */
    connect_new(h);
    CHECK(seen.count[BT_EV_CONNECTED] == 1);
    CHECK(bt_host_wait_ms(h, 0) == 0);              /* connected: nothing left running */
    bt_host_close(h);

    h = start(SIM_MOUSE, true);
    sim.mute = true;
    bt_host_tick(h, 5000);
    CHECK(bt_scan(h, true) == 0);                   /* a command of 3 s that is never answered */
    CHECK(bt_host_wait_ms(h, 5000) == 3000);
    CHECK(bt_host_wait_ms(h, 7999) == 1);
    CHECK(bt_host_wait_ms(h, 9000) == 1);           /* overdue: not 0, which would sleep for good */
    bt_host_tick(h, 8000);
    CHECK(seen.count[BT_EV_FAILED] == 1 && bt_host_wait_ms(h, 8000) == 0);
    bt_host_close(h);

    h = start(SIM_MOUSE, true);
    CHECK(bt_scan(h, true) == 0);
    sim_pump(&sim);
    sim_advertise(&sim);
    CHECK(bt_scan(h, false) == 0);
    sim_pump(&sim);
    sim.out_of_reach = true;
    CHECK(bt_connect(h, &seen.found) == 0);         /* never completes: given up after 10 s */
    sim_pump(&sim);
    CHECK(bt_host_wait_ms(h, 0) == 10000);
    CHECK(bt_host_wait_ms(h, 4000) == 6000);
    bt_host_close(h);
}

/* Random bytes from the air and the adapter must not crash the stack (the sanitizers watch) */
static void garbage(void)
{
    SECTION("garbage");
    for (int round = 0; round < 3000; round++) {
        struct bt_host *h = start(round & 1 ? SIM_KEYBOARD : SIM_MOUSE, round & 2);
        connect_new(h);
        for (int i = 0; i < 40; i++) {
            uint8_t r[80], type = HCI_PKT_ACL;
            sim_random(NULL, r, sizeof r);
            size_t n = 1 + r[0] % 70;
            if (r[1] & 1) {                         /* a well-formed ACL and L2CAP header, random inside */
                put16(r, 0x2040);
                put16(r + 2, (uint16_t)(n + 4));
                put16(r + 4, (uint16_t)n);
                put16(r + 6, r[2] & 1 ? CID_ATT : CID_SMP);
                n += 8;
            } else if (r[1] & 2) {                  /* a well-formed event header */
                type = HCI_PKT_EVENT;
                r[0] = (uint8_t[]){ 0x3E, 0x05, 0x08, 0x0E, 0x0F, 0x13 }[r[2] % 6];
                r[1] = (uint8_t)n;
                n += 2;
            }
            bt_host_rx(h, type, r, n);
            sim_pump(&sim);
        }
        bt_host_close(h);
    }
    CHECK(1);
}

/* Report maps come from the device */
static void random_maps(void)
{
    SECTION("random report maps");
    for (int round = 0; round < 20000; round++) {
        uint8_t *d = malloc(200), report[20];
        sim_random(NULL, d, 200);
        struct hid_map m;
        struct bt_input in;
        hid_parse(&m, d, 1 + round % 200);
        sim_random(NULL, report, sizeof report);
        if (m.n) hid_decode(&m, m.f[0].report_id, report, round % 20, &in);
        free(d);
    }
    CHECK(1);
}

int main(void)
{
    for (int kind = SIM_MOUSE; kind <= SIM_KEYBOARD; kind++)
        for (int sc = 0; sc < 2; sc++) pair_use_reconnect(kind, sc, sc);
    for (int sc = 0; sc < 2; sc++) unauthenticated_keyboard(sc);
    keyboard_and_mouse();
    vendor_setup();
    failures();
    sleep_time();
    garbage();
    random_maps();
    return test_end("bt_test");
}
