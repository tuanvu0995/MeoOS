/* L2CAP as Low Energy uses it: reassembly of ACL fragments, three fixed channels, and the connection
 * parameter request of the signalling channel (mice ask for a shorter interval this way). */
#include "bt_int.h"

static void signalling(struct bt_link *l, const uint8_t *p, size_t len)
{
    if (len < 4 || len != 4u + get16(p + 2)) return;
    if (p[0] == 0x12 && len == 12) {                /* connection parameter update request */
        uint16_t min = get16(p + 4), max = get16(p + 6), latency = get16(p + 8), timeout = get16(p + 10);
        bool ok = min >= 6 && max <= 3200 && min <= max && latency <= 499 && timeout >= 10 && timeout <= 3200
                  && timeout * 4u > (1u + latency) * max;
        uint8_t rsp[6] = { 0x13, p[1], 2, 0, ok ? 0 : 1, 0 };
        hci_acl_send(l, CID_LE_SIGNAL, rsp, sizeof rsp);
        if (ok && l->h->cmd_count < HCI_CMD_QUEUE / 2) {  /* a flood must not fill the queue */
            uint8_t u[14] = { 0 };
            put16(u, l->handle);
            memcpy(u + 2, p + 4, 8);
            hci_cmd(l->h, OP_LE_CONN_UPDATE, u, sizeof u);
        }
    } else if (p[0] != 0x01) {                      /* anything else is not understood */
        uint8_t rsp[6] = { 0x01, p[1], 2, 0, 0, 0 };
        hci_acl_send(l, CID_LE_SIGNAL, rsp, sizeof rsp);
    }
}

void l2cap_acl(struct bt_host *h, uint16_t handle_flags, const uint8_t *p, size_t len)
{
    struct bt_link *l = gap_link(h, handle_flags & 0x0FFF);
    if (!l || l->state == LINK_CLOSING) return;
    if ((handle_flags & 0x3000) != 0x1000) {        /* first fragment */
        l->rx_len = l->rx_want = 0;
        if (len < 4 || get16(p) > L2CAP_RX_MAX) return;
        l->rx_want = get16(p) + 4;
    } else if (!l->rx_want) {
        return;
    }
    if (len > (size_t)(l->rx_want - l->rx_len)) { l->rx_want = 0; return; }
    memcpy(l->rx + l->rx_len, p, len);
    l->rx_len += (uint16_t)len;
    if (l->rx_len < l->rx_want) return;
    uint16_t cid = get16(l->rx + 2), n = l->rx_want - 4;
    l->rx_want = 0;
    if (cid == CID_ATT) gatt_rx(l, l->rx + 4, n);
    else if (cid == CID_SMP) smp_rx(l, l->rx + 4, n);
    else if (cid == CID_LE_SIGNAL) signalling(l, l->rx + 4, n);
}
