/* Is it still the disk that was asked about (include/diskseen.h)? */
#include "diskseen.h"
#include "sha256.h"

#define END_BYTES   (1u << 20)          /* at each end of the disk */
#define PART_BYTES  (64u << 10)         /* at the start of each partition */

bool disk_identity_same(const struct disk_identity *a, const struct disk_identity *b)
{
    return !__builtin_strcmp(a->model, b->model) && !__builtin_strcmp(a->serial, b->serial) && a->nsid == b->nsid &&
           a->sector_size == b->sector_size && a->sectors == b->sectors &&
           !__builtin_memcmp(a->eui64, b->eui64, 8) && !__builtin_memcmp(a->nguid, b->nguid, 16);
}

/* count sectors from 'first' into the hash; what cannot be read counts as such */
static void hash_sectors(struct sha256 *h, const struct gpt_io *io, uint64_t first, uint64_t count, uint8_t *buf)
{
    if (first >= io->sectors) return;
    if (count > io->sectors - first) count = io->sectors - first;
    uint32_t most = 4096 / io->sector_size;
    for (uint64_t at = 0; at < count; ) {
        uint32_t n = count - at < most ? (uint32_t)(count - at) : most;
        uint8_t read = !io->read(io->ctx, first + at, buf, n);
        sha256_update(h, &read, 1);
        if (read) sha256_update(h, buf, (size_t)n * io->sector_size);
        at += n;
    }
}

/* The protective MBR, both GPT headers (each holds the checksum of its entries) and the entries in use */
static void table_hash(const struct gpt_io *io, struct disk_seen_work *w, uint8_t out[32])
{
    struct sha256 h;
    sha256_init(&h);
    hash_sectors(&h, io, 0, 2, w->buf);
    hash_sectors(&h, io, io->sectors - 1, 1, w->buf);
    int r = gpt_read(io, &w->table, w->buf);
    sha256_update(&h, &r, sizeof(r));
    if (r == GPT_OK)
        for (unsigned i = 0; i < w->table.nparts; i++) sha256_update(&h, &w->table.part[i], sizeof(w->table.part[i]));
    sha256_final(&h, out);
}

/* The first and last MiB, and the start of every partition of a GPT or an MBR */
static void content_hash(const struct gpt_io *io, struct disk_seen_work *w, uint8_t out[32])
{
    struct sha256 h;
    sha256_init(&h);
    uint64_t end = END_BYTES / io->sector_size, part = PART_BYTES / io->sector_size;
    hash_sectors(&h, io, 0, end, w->buf);
    hash_sectors(&h, io, io->sectors > end ? io->sectors - end : 0, end, w->buf);
    int r = gpt_read(io, &w->table, w->buf);
    if (r == GPT_OK) {
        for (unsigned i = 0; i < w->table.nparts; i++) {
            uint64_t n = w->table.part[i].last - w->table.part[i].first + 1;
            hash_sectors(&h, io, w->table.part[i].first, n < part ? n : part, w->buf);
        }
    } else if (r == GPT_MBR && !io->read(io->ctx, 0, w->buf, 1)) {
        uint8_t entries[64];
        __builtin_memcpy(entries, w->buf + 446, sizeof(entries));
        for (unsigned i = 0; i < 4; i++) {
            const uint8_t *e = entries + 16 * i;
            uint32_t first = e[8] | (uint32_t)e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
            uint32_t n = e[12] | (uint32_t)e[13] << 8 | (uint32_t)e[14] << 16 | (uint32_t)e[15] << 24;
            if (e[4] && first) hash_sectors(&h, io, first, n < part ? n : part, w->buf);
        }
    }
    sha256_final(&h, out);
}

static bool answers(const struct disk_seen *seen, const struct disk_probe *probe)
{
    struct disk_identity now;
    __builtin_memset(&now, 0, sizeof(now));
    return !probe->identify(probe->ctx, &now) && disk_identity_same(&seen->identity, &now);
}

bool disk_seen_take(struct disk_seen *seen, const struct disk_identity *registered, const struct disk_probe *probe,
                    const struct gpt_io *io, struct disk_seen_work *w)
{
    __builtin_memset(seen, 0, sizeof(*seen));
    seen->identity = *registered;
    if (!answers(seen, probe)) {
        seen->lost = true;
        return false;
    }
    table_hash(io, w, seen->table);
    content_hash(io, w, seen->content);
    return true;
}

static bool same_table(const struct disk_seen *seen, const struct gpt_io *io, struct disk_seen_work *w)
{
    uint8_t now[32];
    table_hash(io, w, now);
    return !__builtin_memcmp(now, seen->table, sizeof(now));
}

bool disk_seen_write(struct disk_seen *seen, const struct disk_probe *probe, const struct gpt_io *io,
                     struct disk_seen_work *w)
{
    if (seen->lost) return false;
    bool ok = answers(seen, probe);
    if (ok && !seen->written) {
        uint8_t now[32];
        content_hash(io, w, now);
        ok = same_table(seen, io, w) && !__builtin_memcmp(now, seen->content, sizeof(now));
    }
    seen->written |= ok;
    seen->lost = !ok;
    return ok;
}

bool disk_seen_table_written(struct disk_seen *seen, const struct gpt_io *io, struct disk_seen_work *w)
{
    if (!seen->lost) table_hash(io, w, seen->table);
    return !seen->lost;
}

bool disk_seen_phase(struct disk_seen *seen, const struct disk_probe *probe, const struct gpt_io *io,
                     struct disk_seen_work *w)
{
    if (!seen->lost) seen->lost = !answers(seen, probe) || !same_table(seen, io, w);
    return !seen->lost;
}
