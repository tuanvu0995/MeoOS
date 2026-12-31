/* Broadcom patch RAM download: "download minidriver", the records of the .hcd file as they are, then a reset.
 * A file that does not parse as a whole, or holds any other command than a patch is made of, is not sent at
 * all. */
#include "bt_int.h"
#include "bt_bcm.h"

#define APPLE_VENDOR_ID         0x05ac  /* Apple's adapters are Broadcom ones */
#define OP_RESET                0x0C03
#define OP_DOWNLOAD_MINIDRIVER  0xFC2E
#define OP_WRITE_RAM            0xFC4C
#define OP_LAUNCH_RAM           0xFC4E
#define AFTER_MINIDRIVER_MS     50
#define AFTER_LAUNCH_MS         250

enum { BCM_START, BCM_RECORDS, BCM_DONE };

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

static int next(struct hci_transport *t, const uint8_t *ret, size_t ret_len, struct hci_cmd *cmd)
{
    struct bt_bcm *b = t->vendor_data;
    (void)ret;
    (void)ret_len;                                      /* the stack stops on a failed command itself */
    if (!b || !b->fw) return 0;
    if (b->step == BCM_START) {
        if (!well_formed(b->fw, b->len)) return 0;
        cmd->opcode = OP_DOWNLOAD_MINIDRIVER;
        cmd->len = 0;
        b->off = 0;
        b->step = BCM_RECORDS;
        return 1;
    }
    if (b->step == BCM_DONE) return 0;
    if (b->off == b->len) {                             /* the last record started the patch */
        cmd->opcode = OP_RESET;
        cmd->len = 0;
        cmd->wait_ms = AFTER_LAUNCH_MS;
        b->step = BCM_DONE;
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

const struct bt_vendor bt_bcm_vendor = { .name = "broadcom", .match = match, .next = next };
