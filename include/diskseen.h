/* The disk as it was when somebody was asked about it, and the check that it still is that disk (lib/diskseen.c,
 * docs/system/disks-design.md 6.2). The identity is asked of the hardware again each time, not of the list. No heap and
 * no kernel services: tests/host/diskseen_test.c. */
#pragma once
#include "gpt.h"

#define DISK_MODEL_MAX  41              /* bytes, with the terminating 0 */
#define DISK_SERIAL_MAX 41

/* What a drive says it is */
struct disk_identity {
    char     model[DISK_MODEL_MAX];     /* printable ASCII, trimmed (disk_text()), empty if unknown */
    char     serial[DISK_SERIAL_MAX];
    uint32_t nsid;                      /* NVMe: the namespace, else 0 */
    uint8_t  eui64[8], nguid[16];       /* NVMe: its identifiers, zero if it has none */
    uint32_t sector_size;               /* bytes */
    uint64_t sectors;
};

bool disk_identity_same(const struct disk_identity *a, const struct disk_identity *b);

/* How the hardware is asked now: 0 and *out filled, or an error: the drive is gone or does not answer. */
struct disk_probe {
    int (*identify)(void *ctx, struct disk_identity *out);
    void *ctx;
};

struct disk_seen {
    struct disk_identity identity;
    uint8_t table[32];                  /* SHA-256 of what says which partitions there are */
    uint8_t content[32];                /* SHA-256 of what a first write would destroy first */
    bool    written;                    /* the first write was allowed */
    bool    lost;                       /* a check failed: nothing is allowed any more */
};

struct disk_seen_work {
    struct gpt_table table;
    uint8_t buf[4096];
};

/* Remember the disk. registered: the identity the person was shown. False: the hardware says otherwise, or does
 * not answer. */
bool disk_seen_take(struct disk_seen *seen, const struct disk_identity *registered, const struct disk_probe *probe,
                    const struct gpt_io *io, struct disk_seen_work *work);
/* Before every write. The identity is asked again; before the first write the partition table and the start and
 * end of the disk and of every partition are read again too. False, for this and every later call: write nothing. */
bool disk_seen_write(struct disk_seen *seen, const struct disk_probe *probe, const struct gpt_io *io,
                     struct disk_seen_work *work);
/* The job has written its partition table and synced: from now on this is the table to expect. */
bool disk_seen_table_written(struct disk_seen *seen, const struct gpt_io *io, struct disk_seen_work *work);
/* At the start of every later phase of a job: the identity and the partition table. */
bool disk_seen_phase(struct disk_seen *seen, const struct disk_probe *probe, const struct gpt_io *io,
                     struct disk_seen_work *work);
