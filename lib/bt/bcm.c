/* Broadcom setup: Read Local Version, then the patch if there is one (patch RAM download: "download
 * minidriver", the records of the .hcd file as they are, a reset, and Read Local Version again), then Read
 * Local Name. A file that does not parse as a whole, or holds any other command than a patch is made of, is
 * not sent at all. Linux: drivers/bluetooth/btbcm.c. */
#include "bt_int.h"
#include "bt_bcm.h"

#define APPLE_VENDOR_ID         0x05ac  /* Apple's adapters are Broadcom ones */
#define OP_RESET                0x0C03
#define OP_READ_NAME            0x0C14
#define OP_READ_VERSION         0x1001
#define OP_DOWNLOAD_MINIDRIVER  0xFC2E
#define OP_WRITE_RAM            0xFC4C
#define OP_LAUNCH_RAM           0xFC4E
#define AFTER_MINIDRIVER_MS     50
#define AFTER_LAUNCH_MS         250

enum { BCM_START, BCM_VERSION, BCM_RECORDS, BCM_NAME, BCM_DONE };

static const struct { uint16_t subver; const char *name; } chips[] = {
    { 0x2105, "BCM20703A1" }, { 0x210b, "BCM43142A0" }, { 0x2112, "BCM4314A0" }, { 0x2118, "BCM20702A0" },
    { 0x2126, "BCM4335A0" }, { 0x220e, "BCM20702A1" }, { 0x230f, "BCM4356A2" }, { 0x4106, "BCM4335B0" },
    { 0x410e, "BCM20702B0" }, { 0x6109, "BCM4335C0" }, { 0x610c, "BCM4354" }, { 0x6607, "BCM4350C5" },
};

const char *bt_bcm_chip(uint16_t subver)
{
    for (unsigned i = 0; i < sizeof chips / sizeof chips[0]; i++) if (chips[i].subver == subver) return chips[i].name;
    return NULL;
}

int bt_bcm_fw_file(const char *file, uint16_t vendor, uint16_t product)
{
    static const char hex[] = "0123456789abcdef";
    char tail[] = "-vvvv-pppp.hcd";
    for (int i = 0; i < 4; i++) {
        tail[1 + i] = hex[vendor >> (12 - 4 * i) & 15];
        tail[6 + i] = hex[product >> (12 - 4 * i) & 15];
    }
    size_t n = strlen(file), k = sizeof tail - 1;
    if (n <= k) return 0;                               /* a chip name comes first */
    for (size_t i = 0; i < k; i++) {
        char c = file[n - k + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != tail[i]) return 0;
    }
    return n - k == 3 && !memcmp(file, "BCM", 3) ? 1 : 2;
}

static bool match(uint16_t vendor, uint16_t product)
{
    (void)product;
    return vendor == BT_BCM_VENDOR_ID || vendor == APPLE_VENDOR_ID;
}

/* Records of opcode (2, little endian), length (1), parameters */
static bool well_formed(const uint8_t *p, size_t len)
{
    size_t off = 0;
    while (len - off >= 3 && len - off - 3 >= p[off + 2]) {
        uint16_t opcode = get16(p + off);
        if (opcode != OP_WRITE_RAM && opcode != OP_LAUNCH_RAM) return false;
        off += 3u + p[off + 2];
    }
    return len && off == len;
}

static int send(struct bt_bcm *b, struct hci_cmd *cmd, uint16_t opcode, int step)
{
    cmd->opcode = opcode;
    cmd->len = 0;
    b->step = step;
    return 1;
}

/* ret: the return parameters of the previous command; the stack stops on a failed one itself */
static int next(struct hci_transport *t, const uint8_t *ret, size_t ret_len, struct hci_cmd *cmd)
{
    struct bt_bcm *b = t->vendor_data;
    if (!b) return 0;
    switch (b->step) {
    case BCM_START:
        return send(b, cmd, OP_READ_VERSION, BCM_VERSION);
    case BCM_VERSION:
        if (ret_len >= 8) {                             /* HCI version, revision, LMP version, maker, subversion */
            b->hci_ver = ret[0];
            b->hci_rev = get16(ret + 1);
            b->subver = get16(ret + 6);
        }
        if (b->patched || !b->fw || !well_formed(b->fw, b->len)) return send(b, cmd, OP_READ_NAME, BCM_NAME);
        b->off = 0;
        return send(b, cmd, OP_DOWNLOAD_MINIDRIVER, BCM_RECORDS);
    case BCM_RECORDS: {
        if (b->off == b->len) {                         /* the last record started the patch */
            b->patched = true;
            send(b, cmd, OP_RESET, BCM_START);
            cmd->wait_ms = AFTER_LAUNCH_MS;
            return 1;
        }
        const uint8_t *r = b->fw + b->off;
        if (b->off == 0) cmd->wait_ms = AFTER_MINIDRIVER_MS;
        cmd->opcode = get16(r);
        cmd->len = r[2];
        memcpy(cmd->data, r + 3, r[2]);
        b->off += 3u + r[2];
        return 1;
    }
    case BCM_NAME: {
        size_t n = ret_len < sizeof b->name - 1 ? ret_len : sizeof b->name - 1;
        if (n) memcpy(b->name, ret, n);
        b->name[n] = 0;                                 /* the name is zero padded up to 248 bytes */
        b->step = BCM_DONE;
        return 0;
    }
    default:
        return 0;
    }
}

const struct bt_vendor bt_bcm_vendor = { .name = "broadcom", .match = match, .next = next };
