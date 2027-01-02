/* The Bluetooth service: one task that owns the host stack (lib/bt/) for the adapter a driver added, feeds it
 * the adapter's packets and the clock, turns keyboard and mouse reports into input events, keeps the paired
 * devices, and serves the top bar (gui/bt_gui.c), System Settings (the C3_bt_* calls, include/bt_service.h)
 * and the "bt" command. The task starts with the adapter and reads what was saved in SAVED_FILE (root only):
 * whether Bluetooth is on, and the paired devices with their keys. While it is off nothing is sent to the
 * adapter. While it is on, the paired devices are connected again whenever they are in reach.
 * See docs/drivers/bluetooth.md. */
#include "kernel.h"
#include "ksync.h"
#include "c3os.h"
#include "vfs.h"
#include "proc.h"
#include "sandbox.h"
#include "monocypher.h"
#include "hidinput.h"
#include "bluetooth.h"
#include "bt_bcm.h"
#include "bt.h"
#include "bt_service.h"
#include "firmware.h"
#include <string.h>

#define QUEUE_LEN   16
#define PACKET_MAX  (4 + 1021)
#define FW_MAX      (256 * 1024)
#define FW_DIR      FIRMWARE_DIR "/brcm"
#define FW_OLD      "bluetooth/%04x-%04x.hcd"          /* below FIRMWARE_DIR, as FW_NAME is */
#define FW_NAME     "brcm/BCM-%04x-%04x.hcd"
#define DATA_WAIT_MS 30000              /* for the file system, at boot */
#define FOUND_MAX   16
#define SAVED_DIR   "/data/system"
#define SAVED_FILE  SAVED_DIR "/bluetooth"
#define SAVED_NEW   SAVED_DIR "/bluetooth.new"

/* what drivers hand over, under qlock */
static struct rmutex qlock = RMUTEX_INIT;
static struct hci_transport *adapter;   /* NULL: none */
static struct hci_transport *opened_t;  /* the one the host runs on, under lock */
static unsigned generation;             /* moves when the adapter comes or goes */
static struct { uint8_t type; uint16_t len; uint8_t data[PACKET_MAX]; } queue[QUEUE_LEN];
static unsigned qhead, qcount;
static sem_t wake;
static bool started;                    /* the task runs: since the first adapter */

/* the host and what it reported, under lock (taken before the driver's locks, never while holding qlock) */
static struct rmutex lock = RMUTEX_INIT;
static struct bt_host *host;
static uint8_t *firmware;
static bool loaded, powered, store_wanted;
static volatile uint32_t version;       /* of what bluetooth_status() returns */
static struct paired {
    struct bt_bond bond;
    char name[BT_NAME_MAX + 2];
    uint8_t kind;                       /* C3_BT_KEYBOARD... */
    bool held;                          /* the user disconnected it: not given to the host */
    uint8_t state;                      /* C3_BT_IDLE... */
    uint32_t since;                     /* C3_BT_CONNECTING: when */
} paired[BT_MAX_BONDS];
static unsigned npaired;
static struct device { bool used; struct bt_addr addr; uint8_t keys[8], buttons; } devices[BT_MAX_LINKS];
static struct found { struct bt_addr addr; int8_t rssi; uint8_t kind; char name[BT_NAME_MAX + 1]; } found[FOUND_MAX];
static unsigned nfound;
static uint32_t scan_until;             /* while looking for devices to pair; 0: not looking */
static struct { bool ready, failed, bonds_given; } state;
/* the pairing under way: with whom (as found, and the identity it gave), the passkey to type, how it ended */
static struct { bool on, show; struct found who; struct bt_addr identity; uint32_t passkey; int result; } pairing;

static uint32_t now_ms(void) { return (uint32_t)(platform_time_us() / 1000); }
static bool expired(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }
static void random_fill(void *arg, uint8_t *out, size_t len) { (void)arg; random_bytes(out, len); }
static bool same(const struct bt_addr *a, const struct bt_addr *b) { return !memcmp(a, b, sizeof(*a)); }
static void changed(void) { version++; }

/* ---- for drivers ---- */
static void bluetooth_task(void *arg);

bool bluetooth_add(struct hci_transport *t)
{
    rmutex_lock(&qlock);
    bool ok = !adapter;
    if (ok) {
        adapter = t;
        generation++;
        qcount = 0;
        if (!started) {
            sem_init(&wake, 0);
            started = task_create("bluetooth", bluetooth_task, NULL, 12288, 3, NULL) >= 0;
        }
        if (started) sem_post(&wake);
    }
    rmutex_unlock(&qlock);
    return ok;
}

void bluetooth_remove(struct hci_transport *t)
{
    rmutex_lock(&qlock);
    if (adapter == t) {
        adapter = NULL;
        generation++;
        qcount = 0;
        if (started) sem_post(&wake);
    }
    rmutex_unlock(&qlock);
}

void bluetooth_rx(struct hci_transport *t, uint8_t type, const uint8_t *data, size_t len)
{
    rmutex_lock(&qlock);
    if (adapter == t && qcount < QUEUE_LEN && len <= PACKET_MAX) {
        unsigned i = (qhead + qcount++) % QUEUE_LEN;
        queue[i].type = type;
        queue[i].len = (uint16_t)len;
        memcpy(queue[i].data, data, len);
        sem_post(&wake);
    }
    rmutex_unlock(&qlock);
}

/* ---- the paired devices, saved: a header (magic, on) and the records ---- */
static const uint8_t magic[4] = { 'C', '3', 'B', 'T' };
struct record { struct bt_bond bond; char name[BT_NAME_MAX + 1]; uint8_t kind; };

/* Read once the file system is there; false: not yet */
static bool load(void)
{
    int fd = vfs_open(SAVED_FILE, VO_READ);
    if (fd == VE_NOENT) return true;
    if (fd < 0) return false;
    uint8_t head[8];
    struct record r;
    if (vfs_read(fd, head, sizeof(head)) == (int)sizeof(head) && !memcmp(head, magic, 4)) {
        powered = head[4];
        while (npaired < BT_MAX_BONDS && vfs_read(fd, &r, sizeof(r)) == (int)sizeof(r))
            if (memchr(r.name, 0, sizeof(r.name)) && r.kind <= C3_BT_PHONE) {
                struct paired *p = &paired[npaired++];
                *p = (struct paired){ .bond = r.bond, .kind = r.kind };
                memcpy(p->name, r.name, sizeof(r.name));
            }
    }
    crypto_wipe(&r, sizeof(r));
    vfs_close(fd);
    return true;
}

/* Write what is to be kept: a copy is taken under lock, the file written without it */
static void store(void)
{
    static struct record r[BT_MAX_BONDS];
    uint8_t head[8] = { 'C', '3', 'B', 'T' };
    rmutex_lock(&lock);
    store_wanted = false;
    unsigned n = npaired;
    head[4] = powered;
    memset(r, 0, sizeof(r));
    for (unsigned i = 0; i < n; i++) {
        r[i].bond = paired[i].bond;
        memcpy(r[i].name, paired[i].name, sizeof(r[i].name) - 1);
        r[i].kind = paired[i].kind;
    }
    rmutex_unlock(&lock);
    vfs_mkdir("/data");
    vfs_mkdir(SAVED_DIR);
    int fd = vfs_create(SAVED_NEW, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    bool ok = fd >= 0;
    if (ok) {
        vfs_chmod(SAVED_NEW, 0600);
        ok = vfs_write(fd, head, sizeof(head)) == (int)sizeof(head);
        if (ok && n) ok = vfs_write(fd, r, (uint32_t)(n * sizeof(r[0]))) == (int)(n * sizeof(r[0]));
        ok = vfs_fsync(fd) >= 0 && ok;
        ok = vfs_close(fd) >= 0 && ok;
    }
    crypto_wipe(r, sizeof(r));
    /* the rename replaces the old file in one step: a power cut leaves the old or the new one */
    if (!ok || vfs_rename(SAVED_NEW, SAVED_FILE) < 0) {
        vfs_remove(SAVED_NEW);
        kprintf("[bt] cannot write %s\n", SAVED_FILE);
    }
}

static struct paired *paired_of(const struct bt_addr *a)
{
    for (unsigned i = 0; i < npaired; i++)
        if (same(&paired[i].bond.addr, a)) return &paired[i];
    return NULL;
}

/* ---- events of the host (called with lock held) ---- */
static struct device *device_of(const struct bt_addr *a)
{
    struct device *free = NULL;
    for (int i = 0; i < BT_MAX_LINKS; i++) {
        if (devices[i].used && same(&devices[i].addr, a)) return &devices[i];
        if (!devices[i].used && !free) free = &devices[i];
    }
    if (free) *free = (struct device){ .used = true, .addr = *a };
    return free;
}

/* A device that goes away must not leave a key or button down */
static void release(struct device *d)
{
    static const uint8_t none[8];
    hidinput_keyboard(d->keys, none);
    hidinput_mouse(&d->buttons, 0, 0, 0, 0);
    d->used = false;
}

static void input(const struct bt_addr *a, const struct bt_input *in)
{
    struct device *d = device_of(a);
    if (!d) return;
    if (in->kind == BT_INPUT_KEYBOARD) {
        uint8_t report[8] = { in->modifiers, 0 };
        memcpy(report + 2, in->keys, 6);
        hidinput_keyboard(d->keys, report);
    } else {
        hidinput_mouse(&d->buttons, in->buttons, in->dx, in->dy, in->wheel);
    }
}

/* What a device is, from the appearance it advertises (Bluetooth Assigned Numbers, 2.6) */
static uint8_t kind_of(uint16_t appearance)
{
    if (appearance == 0x03C1) return C3_BT_KEYBOARD;
    if (appearance == 0x03C2) return C3_BT_MOUSE;
    unsigned category = appearance >> 6;
    if (category == 0x21 || category == 0x25) return C3_BT_AUDIO;     /* audio sink, earbud and headset */
    if (category == 0x01) return C3_BT_PHONE;
    return C3_BT_OTHER;
}

static void add_found(const struct bt_event *e)
{
    unsigned i = 0;
    while (i < nfound && !same(&found[i].addr, &e->addr)) i++;
    if (i == FOUND_MAX) return;
    if (i == nfound) found[nfound++] = (struct found){ .addr = e->addr };
    struct found *f = &found[i];
    f->rssi = e->rssi;
    if (e->appearance && kind_of(e->appearance) != f->kind) { f->kind = kind_of(e->appearance); changed(); }
    if (e->name[0] && strcmp(f->name, e->name)) { memcpy(f->name, e->name, sizeof(f->name)); changed(); }
}

static void bonded(const struct bt_bond *b)
{
    struct paired *p = paired_of(&b->addr);
    if (!p && npaired < BT_MAX_BONDS) p = &paired[npaired++];
    if (!p) return;
    *p = (struct paired){ .bond = *b, .state = C3_BT_CONNECTING, .since = now_ms() };
    if (pairing.on) {
        memcpy(p->name, pairing.who.name, sizeof(pairing.who.name));
        p->kind = pairing.who.kind;
        pairing.identity = b->addr;
    }
    if (!p->name[0]) strcpy(p->name, "Device");
    store_wanted = true;
}

static bool pairing_with(const struct bt_addr *a)
{
    return pairing.on && (same(a, &pairing.who.addr) || same(a, &pairing.identity));
}

static void pairing_ends(int result)
{
    pairing.on = pairing.show = false;
    pairing.result = result;
}

/* "[bt] 05ac:8290 BCM20703A1, HCI 6.4096, name "..."": what a Broadcom adapter said about itself at setup */
static void say_ready(const struct hci_transport *t)
{
    const struct bt_bcm *b = t ? t->vendor_data : NULL;
    if (!b || !b->step) { kprintf("[bt] adapter ready\n"); return; }
    const char *chip = bt_bcm_chip(b->subver);
    kprintf("[bt] %04x:%04x %s, HCI %u.%u, subversion %04x, name \"%s\"%s, ready\n", t->vendor, t->product,
            chip ? chip : "Broadcom", b->hci_ver, b->hci_rev, b->subver, b->name,
            b->patched ? ", patched" : b->fw ? ", the patch file is not one: not sent" : "");
}

static void event(void *arg, const struct bt_event *e)
{
    (void)arg;
    struct paired *p = paired_of(&e->addr);
    if (e->type != BT_EV_INPUT && e->type != BT_EV_FOUND) changed();
    switch (e->type) {
    case BT_EV_READY:
        state.ready = true;
        say_ready(opened_t);
        break;
    case BT_EV_FAILED:
        state.failed = true;
        kprintf("[bt] adapter does not answer or cannot be used\n");
        break;
    case BT_EV_FOUND:
        if (!p) add_found(e);
        break;
    case BT_EV_CONNECTED:
        if (p) p->state = C3_BT_CONNECTED;
        if (pairing_with(&e->addr)) pairing_ends(1);
        kprintf("[bt] device connected\n");
        break;
    case BT_EV_DISCONNECTED: {
        if (p && p->state == C3_BT_CONNECTED) p->state = C3_BT_IDLE;
        if (pairing_with(&e->addr)) pairing_ends(-1);
        struct device *d = device_of(&e->addr);
        if (d) release(d);
        kprintf("[bt] device disconnected (reason %u)\n", e->reason);
        break;
    }
    case BT_EV_PASSKEY:
        if (pairing_with(&e->addr)) { pairing.passkey = e->passkey; pairing.show = true; }
        break;
    case BT_EV_BONDED:
        bonded(e->bond);
        break;
    case BT_EV_PAIR_FAILED:
        if (pairing_with(&e->addr)) pairing_ends(-1);
        kprintf("[bt] pairing failed (reason %u)\n", e->reason);
        break;
    case BT_EV_INPUT:
        input(&e->addr, e->input);
        break;
    }
}

/* ---- the task ---- */
/* The vendor's patch for this adapter, if the user installed one (docs/drivers/firmware.md): in FW_DIR as Linux names it
 * (bt_bcm_fw_file), else FW_OLD. The setup state is zeroed here for every open. */
static void load_firmware(struct hci_transport *t)
{
    struct bt_bcm *bcm = t->vendor_data;
    if (!bcm) return;
    *bcm = (struct bt_bcm){ 0 };
    char name[VNAME_MAX + 16];
    struct vdirent de;
    int best = 0, dir = vfs_opendir(FW_DIR);
    while (dir >= 0 && vfs_readdir(dir, &de) == 1) {
        int how = de.type == VT_FILE ? bt_bcm_fw_file(de.name, t->vendor, t->product) : 0;
        if (how > best) { best = how; ksnprintf(name, sizeof(name), "brcm/%s", de.name); }
    }
    if (dir >= 0) vfs_close(dir);
    if (!best) {
        struct vstat st;
        ksnprintf(name, sizeof(name), FIRMWARE_DIR "/" FW_OLD, t->vendor, t->product);
        /* the name that is asked of the user is Linux's, unless the older one is there */
        ksnprintf(name, sizeof(name), vfs_stat(name, &st) ? FW_NAME : FW_OLD, t->vendor, t->product);
    }
    struct firmware_request want = { "usb_bt", "Bluetooth", name, false };
    size_t got;
    int r = firmware_load(&want, FW_MAX, heap_caller(), &firmware, &got);
    if (r == VE_NOENT || r == VE_INVAL) {
        kprintf("[bt] %04x:%04x: no patch in " FW_DIR " (<chip>-%04x-%04x.hcd): the adapter runs what is in its ROM\n",
                t->vendor, t->product, t->vendor, t->product);
        return;
    }
    if (r) return;
    bcm->fw = firmware;
    bcm->len = got;
    kprintf("[bt] loading " FIRMWARE_DIR "/%s\n", name);
}

static void close_host(void)
{
    if (host) bt_host_close(host);
    host = NULL;
    for (int i = 0; i < BT_MAX_LINKS; i++) if (devices[i].used) release(&devices[i]);
    for (unsigned i = 0; i < npaired; i++) paired[i].state = C3_BT_IDLE;
    kfree(firmware);
    firmware = NULL;
    memset(&state, 0, sizeof(state));
    if (pairing.on) pairing_ends(-1);
    nfound = 0;
    scan_until = 0;
    changed();
}

static void open_host(struct hci_transport *t)
{
    static const struct bt_vendor *const vendors[] = { &bt_bcm_vendor };
    load_firmware(t);
    opened_t = t;
    struct bt_config cfg = { .event = event, .random = random_fill, .vendors = vendors, .nvendors = 1, .now_ms = now_ms() };
    host = bt_host_open(t, &cfg);
    changed();
}

/* Bluetooth switched off: the adapter forgets its connections and stops scanning (HCI_Reset) */
static void reset_adapter(struct hci_transport *t)
{
    static const uint8_t reset[3] = { 0x03, 0x0C, 0 };
    t->ops->send(t, HCI_PKT_COMMAND, reset, sizeof(reset));
}

/* The service's own timeouts: the end of a look for devices, a device waited for in vain. The time left until
 * the next one, 0: none. */
static uint32_t timeouts(uint32_t now)
{
    uint32_t wait = 0;
    if (scan_until) {
        if (expired(now, scan_until)) {
            scan_until = 0;
            if (host) bt_scan(host, false);
            changed();
        } else {
            wait = scan_until - now;
        }
    }
    for (unsigned i = 0; i < npaired; i++) {
        struct paired *p = &paired[i];
        if (p->state != C3_BT_CONNECTING) continue;
        uint32_t end = p->since + C3_BT_REACH_MS;
        if (expired(now, end)) { p->state = C3_BT_UNREACHABLE; changed(); }
        else if (!wait || end - now < wait) wait = end - now;
    }
    return wait;
}

static void bluetooth_task(void *arg)
{
    static uint8_t data[PACKET_MAX];
    unsigned opened = 0;
    uint32_t wait = 0;                  /* until the next timeout, 0: none is running */
    struct vstat st;
    (void)arg;
    for (uint32_t t0 = now_ms(); vfs_stat("/data", &st) && now_ms() - t0 < DATA_WAIT_MS; ) task_sleep(100);
    for (;;) {
        sem_wait_timeout(&wake, wait);  /* posted for a packet, a request, an adapter that comes or goes */
        rmutex_lock(&lock);
        if (!loaded) loaded = load();
        rmutex_lock(&qlock);
        struct hci_transport *t = adapter;
        unsigned gen = generation;
        rmutex_unlock(&qlock);
        bool want = t && powered && loaded;
        if (gen != opened || want != (host != NULL)) {
            if (host && gen == opened) reset_adapter(t);
            opened = gen;
            close_host();
            if (want) open_host(t);
        }
        if (host) bt_host_tick(host, now_ms());
        while (host) {
            uint8_t type = 0;
            size_t len = 0;
            rmutex_lock(&qlock);
            if (qcount && generation == opened) {
                type = queue[qhead].type;
                len = queue[qhead].len;
                memcpy(data, queue[qhead].data, len);
                qhead = (qhead + 1) % QUEUE_LEN;
                qcount--;
            }
            rmutex_unlock(&qlock);
            if (!type) break;
            bt_host_rx(host, type, data, len);
        }
        if (host && state.ready && !state.bonds_given) {   /* the paired devices, once it can take them */
            state.bonds_given = true;
            for (unsigned i = 0; i < npaired; i++)
                if (!paired[i].held) bt_bond_add(host, &paired[i].bond);
        }
        uint32_t now = now_ms(), mine = timeouts(now);
        wait = host ? bt_host_wait_ms(host, now) : 0;
        if (mine && (!wait || mine < wait)) wait = mine;
        if (!loaded) wait = 500;        /* the file system is not there yet */
        bool save = store_wanted;
        rmutex_unlock(&lock);
        if (save) store();
    }
}

/* ---- requests ---- */
/* Around a request to the host. Its clock is as old as its last tick, which may be long ago; and the request
 * may start a timeout that the sleeping task does not know of. */
static void request_begin(void)
{
    rmutex_lock(&lock);
    if (host) bt_host_tick(host, now_ms());
}

static void request_end(void)
{
    changed();
    rmutex_unlock(&lock);
    rmutex_lock(&qlock);
    if (started) sem_post(&wake);
    rmutex_unlock(&qlock);
}

#ifdef DESIGN_SAMPLE
/* The scenes of the design boards, for tools/bt-ui-shots.py: "bt sample <n>", 0 ends it */
static unsigned sample;
static bool sample_status(struct c3_bt_status *out);
#endif

static struct found *found_of(const struct bt_addr *a)
{
    for (unsigned i = 0; i < nfound; i++)
        if (same(&found[i].addr, a)) return &found[i];
    return NULL;
}

/* 0 or a negative errno */
int bluetooth_request(int op, const struct c3_bt_target *t)
{
    struct bt_addr a = { 0 };
    if (t) { a.type = t->type; memcpy(a.b, t->addr, 6); }
    request_begin();
    bool ready = host && state.bonds_given;
    struct paired *p = t ? paired_of(&a) : NULL;
    struct found *f = t ? found_of(&a) : NULL;
    int r = 0;
#ifdef DESIGN_SAMPLE
    if (sample && (op == C3_BT_POWER_ON || op == C3_BT_POWER_OFF)) { sample = op == C3_BT_POWER_ON ? 1 : 3; op = 0; }
#endif
    switch (op) {
    case C3_BT_POWER_ON:
    case C3_BT_POWER_OFF:
        if (powered != (op == C3_BT_POWER_ON)) { powered = op == C3_BT_POWER_ON; store_wanted = true; }
        break;
    case C3_BT_SCAN:
        if (!ready) { r = -11; break; }
        if (!scan_until) { nfound = 0; bt_scan(host, true); }
        scan_until = now_ms() + C3_BT_SCAN_MS;
        break;
    case C3_BT_CONNECT:
        if (!p) { r = -2; break; }
        if (!ready) { r = -11; break; }
        p->held = false;
        if (p->state != C3_BT_CONNECTED) { p->state = C3_BT_CONNECTING; p->since = now_ms(); }
        bt_bond_add(host, &p->bond);    /* the host connects it when it advertises */
        break;
    case C3_BT_DISCONNECT:
        if (!p) { r = -2; break; }
        p->held = true;
        p->state = C3_BT_IDLE;
        if (ready) bt_forget(host, &a);
        break;
    case C3_BT_PAIR:
        if (!f) { r = -2; break; }
        if (!ready || pairing.on || bt_connect(host, &a)) { r = -16; break; }
        pairing.on = true;
        pairing.show = false;
        pairing.who = *f;
        pairing.identity = a;
        pairing.result = 0;
        break;
    case C3_BT_CANCEL:
        if (!pairing.on) { r = -2; break; }
        if (ready) { bt_disconnect(host, &pairing.who.addr); bt_forget(host, &pairing.identity); }
        pairing_ends(-1);
        break;
    case C3_BT_FORGET:
        if (!p) { r = -2; break; }
        if (ready) bt_forget(host, &a);
        crypto_wipe(&p->bond, sizeof(p->bond));
        *p = paired[--npaired];
        memset(&paired[npaired], 0, sizeof(paired[0]));
        store_wanted = true;
        break;
    }
    request_end();
    return r;
}

static void device_out(struct c3_bt_device *d, const struct bt_addr *a, uint8_t kind, uint8_t st, const char *name)
{
    *d = (struct c3_bt_device){ .id.type = a->type, .kind = kind, .state = st };
    memcpy(d->id.addr, a->b, 6);
    strlcpy(d->name, name, sizeof(d->name));
}

void bluetooth_status(struct c3_bt_status *out)
{
    memset(out, 0, sizeof(*out));
#ifdef DESIGN_SAMPLE
    if (sample_status(out)) return;
#endif
    rmutex_lock(&qlock);
    bool present = adapter;
    rmutex_unlock(&qlock);
    rmutex_lock(&lock);
    out->version = version;
    out->state = !present ? C3_BT_NONE : !powered ? C3_BT_OFF : state.failed ? C3_BT_FAILED :
                 host && state.ready ? C3_BT_ON : C3_BT_STARTING;
    for (unsigned i = 0; i < npaired; i++)
        device_out(&out->devices[out->ndevices++], &paired[i].bond.addr, paired[i].kind, paired[i].state, paired[i].name);
    for (unsigned i = 0; scan_until && i < nfound && out->nnearby < C3_BT_NEARBY; i++)
        if (found[i].name[0] && !paired_of(&found[i].addr))
            device_out(&out->nearby[out->nnearby++], &found[i].addr, found[i].kind, 0, found[i].name);
    if (pairing.on) {
        out->pairing = pairing.show ? 2 : 1;
        out->passkey = pairing.passkey;
        device_out(&out->pair, &pairing.who.addr, pairing.who.kind, 0, pairing.who.name);
    }
    rmutex_unlock(&lock);
}

uint32_t bluetooth_version(void) { return version; }

/* ---- system calls: System Settings only ---- */
static bool is_settings(const struct proc *p) { return p->is_system && !strcmp(p->app_id, SBX_APP_SETTINGS); }

static long sys_bt_status(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -13;
    static struct rmutex out_lock = RMUTEX_INIT;
    static struct c3_bt_status s;
    rmutex_lock(&out_lock);
    bluetooth_status(&s);
    long r = copy_to_user(p, a[0], &s, sizeof(s)) ? -14 : 0;
    rmutex_unlock(&out_lock);
    return r;
}

static long sys_bt_request(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -13;
    struct c3_bt_target t;
    if (a[1] && copy_from_user(p, &t, a[1], sizeof(t))) return -14;
    return bluetooth_request((int)a[0], a[1] ? &t : NULL);
}

SYSCALL(C3_bt_status, PERM_NONE, sys_bt_status);
SYSCALL(C3_bt_request, PERM_NONE, sys_bt_request);

/* ---- the command ---- */
static void print_addr(const struct bt_addr *a)
{
    printf("%02x:%02x:%02x:%02x:%02x:%02x", a->b[5], a->b[4], a->b[3], a->b[2], a->b[1], a->b[0]);
}

/* Switch Bluetooth on and wait for the adapter: 0, or 1 with a message */
static int on(void)
{
    bluetooth_request(C3_BT_POWER_ON, NULL);
    struct c3_bt_status s;
    for (int i = 0; i < 200; i++) {     /* 20 s: a firmware file takes a while */
        bluetooth_status(&s);
        if (s.state == C3_BT_ON) return 0;
        if (s.state == C3_BT_NONE || s.state == C3_BT_FAILED) break;
        task_sleep(100);
    }
    printf("bt: %s\n", s.state == C3_BT_NONE ? "no adapter" : "the adapter does not answer");
    return 1;
}

static int scan(void)
{
    if (on()) return 1;
    printf("scanning for 10 seconds...\n");
    for (int i = 0; i < 10; i++) {
        if (bluetooth_request(C3_BT_SCAN, NULL)) { printf("bt: no adapter ready\n"); return 1; }
        task_sleep(1000);
    }
    rmutex_lock(&lock);
    for (unsigned i = 0; i < nfound; i++) {
        printf("%2u  ", i + 1);
        print_addr(&found[i].addr);
        printf("  %4d dBm  %s\n", found[i].rssi, found[i].name);
    }
    if (!nfound) printf("nothing found: is the device in pairing mode?\n");
    rmutex_unlock(&lock);
    return 0;
}

static int pair(unsigned n)
{
    if (on()) return 1;
    struct c3_bt_target t = { 0 };
    rmutex_lock(&lock);
    bool known = n >= 1 && n <= nfound;
    if (known) { t.type = found[n - 1].addr.type; memcpy(t.addr, found[n - 1].addr.b, 6); }
    rmutex_unlock(&lock);
    if (!known || bluetooth_request(C3_BT_PAIR, &t)) { printf("bt: cannot connect to that now (run bt scan first)\n"); return 1; }
    int result = 0;
    bool shown = false;
    for (int i = 0; i < 300 && !result; i++) {          /* 30 s: the time to type a passkey */
        task_sleep(100);
        rmutex_lock(&lock);
        if (pairing.show && !shown) {
            printf("type %06u on the keyboard, then Enter\n", (unsigned)pairing.passkey);
            shown = true;
        }
        result = pairing.result;
        rmutex_unlock(&lock);
    }
    if (!result) bluetooth_request(C3_BT_CANCEL, NULL);
    printf(result > 0 ? "connected\n" : "bt: could not connect\n");
    return result > 0 ? 0 : 1;
}

static const char *const kinds[] = { "device", "keyboard", "mouse", "audio", "phone" };
static const char *const states[] = { "not connected", "connecting", "connected", "not reachable" };

static int status(void)
{
    static const char *const adapters[] = { "none", "off (bt on)", "starting", "on", "failed" };
    static struct c3_bt_status s;
    bluetooth_status(&s);
    printf("adapter: %s\n", adapters[s.state]);
    for (unsigned i = 0; i < s.ndevices; i++)
        printf("%2u  %-24s %-9s %s\n", i + 1, s.devices[i].name, kinds[s.devices[i].kind], states[s.devices[i].state]);
    return 0;
}

/* "forget <n>", "disconnect <n>", "reconnect <n>": a paired device by its number in the list of "bt" */
static int paired_request(int op, unsigned n)
{
    static struct c3_bt_status s;
    bluetooth_status(&s);
    if (n < 1 || n > s.ndevices || bluetooth_request(op, &s.devices[n - 1].id)) { printf("bt: cannot do that now\n"); return 1; }
    return 0;
}

APP_DEFINE(bt, "[on | off | scan | connect <n> | disconnect <n> | reconnect <n> | forget <n>]", "Bluetooth keyboards and mice", CMD_ROOT, 0)
{
    uint32_t n = 0;
    bool num = argc == 3 && parse_u32(argv[2], &n);
    if (argc == 2 && !strcmp(argv[1], "on")) return on();
    if (argc == 2 && !strcmp(argv[1], "off")) return bluetooth_request(C3_BT_POWER_OFF, NULL) ? 1 : 0;
    if (argc == 2 && !strcmp(argv[1], "scan")) return scan();
    if (num && !strcmp(argv[1], "connect")) return pair(n);
    if (num && !strcmp(argv[1], "disconnect")) return paired_request(C3_BT_DISCONNECT, n);
    if (num && !strcmp(argv[1], "reconnect")) return paired_request(C3_BT_CONNECT, n);
    if (num && !strcmp(argv[1], "forget")) return paired_request(C3_BT_FORGET, n);
#ifdef DESIGN_SAMPLE
    if (num && !strcmp(argv[1], "sample")) { rmutex_lock(&lock); sample = n; changed(); rmutex_unlock(&lock); return 0; }
#endif
    if (argc != 1) { printf("usage: bt [on | off | scan | connect <n> | disconnect <n> | reconnect <n> | forget <n>]\n"); return 1; }
    return status();
}

#ifdef DESIGN_SAMPLE
/* 1 devices, one connected; 2 one connecting and one out of reach; 3 off; 4 System Settings; 5 a passkey */
static bool sample_status(struct c3_bt_status *out)
{
    static const struct { const char *name; uint8_t kind, st[4]; } devs[] = {
        { "Headphones", C3_BT_AUDIO, { C3_BT_CONNECTED, C3_BT_CONNECTING, 0, C3_BT_IDLE } },
        { "Mouse M2", C3_BT_MOUSE, { C3_BT_CONNECTED, C3_BT_IDLE, 0, C3_BT_CONNECTED } },
        { "Keyboard K3", C3_BT_KEYBOARD, { C3_BT_IDLE, C3_BT_UNREACHABLE, 0, C3_BT_CONNECTED } },
        { "Phone", C3_BT_PHONE, { C3_BT_IDLE, C3_BT_IDLE, 0, 0 } },
    };
    static const uint8_t settings_order[] = { 2, 1, 0 };
    unsigned s = sample;
    if (!s) return false;
    out->version = version;
    out->state = s == 3 ? C3_BT_OFF : C3_BT_ON;
    struct bt_addr a = { 0 };
    if (s <= 2) {
        for (unsigned i = 0; i < 4; i++) {
            a.b[0] = (uint8_t)(i + 1);
            device_out(&out->devices[out->ndevices++], &a, devs[i].kind, devs[i].st[s - 1], devs[i].name);
        }
    } else if (s >= 4) {
        for (unsigned i = 0; i < sizeof(settings_order); i++) {
            unsigned d = settings_order[i];
            a.b[0] = (uint8_t)(d + 1);
            device_out(&out->devices[out->ndevices++], &a, devs[d].kind, devs[d].st[3], devs[d].name);
        }
        a.b[0] = 9;
        device_out(&out->nearby[out->nnearby++], &a, C3_BT_AUDIO, 0, "Speaker Mini");
    }
    if (s == 5) {
        out->pairing = 2;
        out->passkey = 605118;
        a.b[0] = 3;
        device_out(&out->pair, &a, C3_BT_KEYBOARD, 0, "Keyboard K3");
    }
    return true;
}
#endif
