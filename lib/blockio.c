/* Byte-addressed access to a struct blockdev (include/hal.h), for the updater and other callers that do
 * not work in sectors. No state and no lock of its own: the driver serialises the sector calls. */
#include "kernel.h"

int blk_read_bytes(const struct blockdev *dev, uint64_t addr, void *buf, uint32_t len)
{
    uint32_t ss = dev->sector_size;
    uint8_t *out = buf, *bounce = NULL;
    int r = 0;
    while (len && r == 0) {
        uint64_t sector = addr / ss;
        uint32_t off = (uint32_t)(addr % ss);
        if (off || len < ss) {                              /* a partial sector goes through a bounce buffer */
            uint32_t n = ss - off < len ? ss - off : len;
            if (!bounce && !(bounce = kmalloc(ss))) return BLK_EIO;
            r = dev->read(dev, sector, bounce, 1);
            if (r == 0) memcpy(out, bounce + off, n);
            out += n; addr += n; len -= n;
        } else {
            uint32_t count = len / ss;
            if (count > dev->max_count) count = dev->max_count;
            r = dev->read(dev, sector, out, count);
            out += count * ss; addr += (uint64_t)count * ss; len -= count * ss;
        }
    }
    kfree(bounce);
    return r;
}

int blk_write_bytes(const struct blockdev *dev, uint64_t addr, const void *buf, uint32_t len)
{
    uint32_t ss = dev->sector_size;
    const uint8_t *in = buf;
    if (addr % ss || len % ss) return BLK_EINVAL;
    int r = 0;
    while (len && r == 0) {
        uint32_t count = len / ss;
        if (count > dev->max_count) count = dev->max_count;
        r = dev->write(dev, addr / ss, in, count);
        in += count * ss; addr += (uint64_t)count * ss; len -= count * ss;
    }
    return r;
}
