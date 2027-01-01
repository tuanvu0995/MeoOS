/* SenFS as the file system on the disk (fs/fsdrv.h). The library is in senfs/ and is used through senfs.h
 * only; how a driver uses it is described in senfs/docs/senfs-driver.md.
 *
 * Locking: the VFS lock covers every call into this file, fsd_periodic() included, so the driver has no lock
 * of its own. The library may read, write and flush the device while the lock is held.
 *
 * Durability: a call that returned is durable after the next commit: within about 5 seconds, or when fsync (of
 * a file or a folder), sync or unmount returns. Closing a file does not commit. A power cut leaves the state of the last commit,
 * so the order of operations is kept: a later one never survives without the earlier ones.
 *
 * Symbolic links made on a host are reported as links and can be renamed and removed; nothing follows one,
 * opens one or changes its owner or mode, and the system creates none.
 *
 * Volumes: vol[0] is the root; up to VFS_VOLUMES_MAX further ones are mounted below it. Every entry point of
 * fsd_* first chooses the volume, `v`, from its path or its handle; what follows works on `v`. The VFS lock
 * makes that safe. Only the root volume is cached by the size of the machine; the others get a small one.
 *
 * Delayed writes (fs/fsd_wb.h): the page cache may hold written data back. While it does for a volume, the
 * library commits nothing there and answers SENFS_ERR_AGAIN where it would have to; every such answer is met
 * here by having the cache write out, committing, and doing the call again (RETRY).
 *
 * A further volume can also be a FAT32 one that another system wrote, a USB stick above all. It is read-only and
 * goes through fs/fatvol.h: `v->fat` is set instead of `v->fs`.
 *
 * Not supported yet: hard links, creating and following symbolic links, extended attributes. */
#include "fsdrv.h"
#include "fsd_wb.h"
#include "fatvol.h"
#include "clock.h"
#include "hal.h"
#include "page.h"
#include "senfs.h"

const char fsd_name[] = "senfs";

#define SECTOR_BLOCK    4096u               /* the library's block */
#define WRITE_CHUNK     (256u << 10)        /* a failed write reports what the earlier chunks wrote */

/* One open file or directory. An inode stays alive while any handle names it, also without a name. */
struct handle {
    struct handle *next;
    struct volume *vol;
    uint64_t ino;
    uint64_t pos;                           /* files */
    int flags;                              /* files: VO_* */
    struct senfs_dir_cursor cur;            /* directories */
    struct fatread_node node;               /* the FAT32 volumes: what was opened */
    union { struct fatread_file file; struct fatread_dir dir; } fat;
};

struct volume {
    struct senfs *fs;                       /* NULL: not mounted, or not a SenFS one */
    struct fatvol *fat;                     /* a FAT32 volume */
    const struct blockdev *dev;
    struct senfs_bdev bdev;
    uint32_t spb;                           /* sectors per block; max_count is never below this */
    bool read_only;
    int reported_error;                     /* the sticky error already told to the log */
    bool reported_corrupt;
    bool said_commit_failed;
    char at[VPATH_MAX];                     /* mount point, "" for the root volume */
    size_t at_len;
    const struct fsd_wb_host *wb;           /* who holds written data back, or NULL */
    bool writing_out;                       /* inside wb->write_out() */
    uint32_t kb_per_s, flush_us;            /* what the device did lately */
    unsigned write_errors;                  /* delayed writes that failed since the last commit */
    int shut;                               /* the driver stopped taking changes (a VE_* value), 0: it has not */
};
static struct volume vol[1 + VFS_VOLUMES_MAX];
static struct volume *v = &vol[0];          /* the volume of the call that runs */
static struct handle *handles;

static bool in_use(const struct volume *m) { return m->fs || m->fat; }

/* ---- which volume ---- */
/* Chooses the volume that holds an absolute, normalised path; returns the path inside it, "/" for its top */
static const char *route_path(const char *path)
{
    for (unsigned i = 1; i <= VFS_VOLUMES_MAX; i++) {
        const struct volume *m = &vol[i];
        if (in_use(m) && !strncmp(path, m->at, m->at_len) && (!path[m->at_len] || path[m->at_len] == '/')) {
            v = &vol[i];
            return path[m->at_len] ? path + m->at_len : "/";
        }
    }
    v = &vol[0];
    return path;
}

/* Is path a mount point, or a folder that holds one? Such a name stays where it is. */
static bool holds_mount(const char *path)
{
    size_t n = strlen(path);
    for (unsigned i = 1; i <= VFS_VOLUMES_MAX; i++)
        if (in_use(&vol[i]) && !strncmp(vol[i].at, path, n) && (!vol[i].at[n] || vol[i].at[n] == '/')) return true;
    return false;
}

/* The numbers of files are unique across the volumes: the volume's place above any number the library gives */
const char *fsd_mount_point(const char *path)
{
    route_path(path);
    return v == &vol[0] ? "/" : v->at;
}

static uint64_t number_of(uint64_t ino) { return ino | (uint64_t)(v - vol) << 48; }

static struct handle *route_handle(void *file)
{
    struct handle *h = file;
    v = h->vol;
    return h;
}

/* ---- memory ----
 *
 * A cached tree node is a little more than 4 KiB and a large machine holds thousands, more than the kernel
 * heap has. They come from the page pool, cut into equal slots. Everything else, and everything when there
 * is no pool, comes from the kernel heap. Slots are reused; their pages go back only at unmount. */
#define SLOT_SIZE       4160u               /* holds a node or a savepoint copy; a multiple of 16 */
#define CHUNK_PAGES     16u
#define CHUNK_SLOTS     (CHUNK_PAGES * PAGE_SIZE / SLOT_SIZE)

struct slot { struct slot *next; };
static struct slot *free_slots;
static struct slot *chunks;                 /* the first slot of each chunk links the chunks */
static volatile unsigned nchunks;

static void *mem_alloc(void *ctx, size_t n)
{
    (void)ctx;
    if (n <= SLOT_SIZE / 2 || n > SLOT_SIZE) return kmalloc_owner(n, OWNER_KERNEL);
    if (!free_slots) {
        uint8_t *c = page_alloc(CHUNK_PAGES);
        if (!c) return kmalloc_owner(n, OWNER_KERNEL);
        ((struct slot *)c)->next = chunks;
        chunks = (struct slot *)c;
        nchunks++;
        for (unsigned i = 1; i < CHUNK_SLOTS; i++) {
            struct slot *s = (struct slot *)(c + i * SLOT_SIZE);
            s->next = free_slots;
            free_slots = s;
        }
    }
    struct slot *s = free_slots;
    free_slots = s->next;
    return s;
}

static void mem_free(void *ctx, void *p)
{
    (void)ctx;
    if (!p) return;
    if (!page_is_pool(p)) { kfree(p); return; }
    struct slot *s = p;
    s->next = free_slots;
    free_slots = s;
}

/* Gives the pages back once no volume is mounted: every slot is free then */
static void mem_release(void)
{
    for (unsigned i = 0; i < 1 + VFS_VOLUMES_MAX; i++)
        if (vol[i].fs) return;
    while (chunks) {
        struct slot *next = chunks->next;
        page_free_n(chunks, CHUNK_PAGES);
        chunks = next;
    }
    free_slots = NULL;
    nchunks = 0;
}

size_t fsd_cache_bytes(void) { return (size_t)nchunks * CHUNK_PAGES * PAGE_SIZE; }

static const struct senfs_mem mem = { .alloc = mem_alloc, .free = mem_free };

/* Cache 1/64 of RAM (256 KiB to 32 MiB), dirty nodes an eighth of that (at most 2 MiB, which bounds how
 * long a commit holds the lock): 2 MiB and 256 KiB with 128 MB of RAM, 32 MiB and 2 MiB with 2 GB.
 * The write buffer, which joins small appends into runs, is 512 KiB from 256 MB of RAM on and 128 KiB below;
 * it comes from the kernel heap, once, at mount. */
static void cache_sizes(struct senfs_mount_opts *o)
{
    uint64_t cache = platform_ram_bytes() / 64;
    if (cache < (256u << 10)) cache = 256u << 10;
    if (cache > (32u << 20)) cache = 32u << 20;
    void *probe = page_alloc(1);
    if (probe) page_free(probe);
    else if (cache > (2u << 20)) cache = 2u << 20;      /* no page pool: the cache shares the kernel heap */
    uint64_t dirty = cache / 8;
    if (dirty > (2u << 20)) dirty = 2u << 20;
    o->cache_bytes = cache;
    o->dirty_bytes = dirty;
    o->wbuf_bytes = probe && platform_ram_bytes() >= (256ull << 20) ? 512u << 10 : 128u << 10;
}

/* ---- block device ---- */
#define MAX_RUN         32u                 /* blocks in one request: 128 KiB */

static int bd_result(int r) { return !r ? 0 : r == BLK_ENODEV ? SENFS_ERR_NODEV : SENFS_ERR_IO; }

static int bd_read(void *ctx, uint64_t block, uint32_t count, void *buf)
{
    const struct volume *m = ctx;
    return bd_result(m->dev->read(m->dev, block * m->spb, buf, count * m->spb));
}

/* A moving average that follows a change within a few samples. */
static void average(uint32_t *a, uint64_t sample)
{
    if (sample > UINT32_MAX / 4) sample = UINT32_MAX / 4;
    *a = *a ? (uint32_t)((*a * 3ull + sample) / 4) : (uint32_t)sample;
}

static int bd_write(void *ctx, uint64_t block, uint32_t count, const void *buf)
{
    struct volume *m = ctx;
    uint64_t t = platform_time_us();
    int r = bd_result(m->dev->write(m->dev, block * m->spb, buf, count * m->spb));
    t = platform_time_us() - t;
    if (!r && t) average(&m->kb_per_s, (uint64_t)count * SECTOR_BLOCK * 1000000 / 1024 / t);
    return r;
}

static int bd_flush(void *ctx)
{
    struct volume *m = ctx;
    uint64_t t = platform_time_us();
    int r = bd_result(m->dev->sync(m->dev));
    if (!r) average(&m->flush_us, platform_time_us() - t);
    return r;
}

static uint64_t bd_size(void *ctx)
{
    const struct volume *m = ctx;
    return m->dev->sectors / m->spb;
}

/* The library's checksum uses the processor's instructions where there are some. Chosen before the first call
 * of the library (every way into it attaches a disk first), and said once. */
static void choose_crc32c(void)
{
    static bool chosen;
    if (chosen) return;
    chosen = true;
    bool used = senfs_crc32c_use_instructions(arch_has_crc32());
    kprintf("[fs] senfs: CRC32C by %s\n", used ? "the processor's instructions" : "tables");
}

/* Gives the chosen volume `v` its device */
static int bd_attach(const struct blockdev *d)
{
    choose_crc32c();
    if (!d->sector_size || SECTOR_BLOCK % d->sector_size || d->max_count < SECTOR_BLOCK / d->sector_size) return VE_INVAL;
    v->dev = d;
    v->spb = SECTOR_BLOCK / d->sector_size;
    v->bdev = (struct senfs_bdev){ .read = bd_read, .write = bd_write, .flush = bd_flush, .size = bd_size, .ctx = v,
                                   .max_blocks = d->max_count / v->spb < MAX_RUN ? d->max_count / v->spb : MAX_RUN };
    return 0;
}

/* ---- errors ---- */
static const char *reason(int e)
{
    switch (e) {
    case SENFS_ERR_NODEV:        return "the disk is gone";
    case SENFS_ERR_NEEDS_REPAIR: return "the free space records are damaged; run 'senfs repair' from a host";
    case SENFS_ERR_NOMEM:        return "no memory to commit";
    case SENFS_ERR_OVERFLOW:     return "a commit would not end; check the disk with 'senfs check' from a host";
    default:                     return "writing to the disk failed";
    }
}

/* Say once that the volume stopped taking changes, and once that damage was met */
/* Once for a row of failures, with what is needed to tell why */
static void report_commit_failure(int r)
{
    if (v->said_commit_failed) return;
    v->said_commit_failed = true;
    struct senfs_info in;
    senfs_stat(v->fs, &in);
    size_t total, used, largest;
    uint32_t blocks;
    heap_stats(&total, &used, &largest, &blocks);
    kprintf("[fs] senfs: commit failed (%d)%s; refused allocation %llu bytes, replay %llu rounds over %llu allocated and "
            "%llu freed ranges, kernel heap %lu KB free, largest %lu KB\n", r, senfs_error(v->fs) ? "" : ", will try again",
            (unsigned long long)in.failed_alloc, (unsigned long long)in.failed_rounds, (unsigned long long)in.failed_log,
            (unsigned long long)in.failed_queue, (unsigned long)((total - used) >> 10), (unsigned long)(largest >> 10));
}

static void report_state(void)
{
    if (!v->fs) return;
    int e = senfs_error(v->fs);
    if (e && e != v->reported_error) {
        v->reported_error = e;
        kprintf("[fs] senfs: the volume takes no more changes (%s); changes since the last commit are lost, reading still works\n", reason(e));
    }
    if (!v->reported_corrupt) {
        struct senfs_info in;
        senfs_stat(v->fs, &in);
        if (in.corrupt_seen) {
            v->reported_corrupt = true;
            kprintf("[fs] senfs: a damaged structure was found; check the disk with 'senfs check' from a host\n");
        }
    }
}

static void data_error(void *ctx, uint64_t ino, uint64_t offset, uint64_t block)
{
    (void)ctx;
    kprintf("[fs] senfs: unreadable or damaged data in inode %u at offset %u KB (disk block %u)\n",
            (unsigned)ino, (unsigned)(offset >> 10), (unsigned)block);
}

static int64_t now_ns(void *ctx)
{
    (void)ctx;
    return (int64_t)time_now_us() * 1000;   /* 0 while the time is unknown */
}

/* May the volume be changed at all? */
static int writable(void)
{
    if (v->fat) return VE_ROFS;
    if (v->shut) return v->shut;
    int e = senfs_error(v->fs);
    return e ? e : v->read_only ? VE_ROFS : 0;
}

/* Everything the cache holds back for the chosen volume goes into its transaction. */
static int write_out(void)
{
    struct volume *m = v;
    if (!m->wb) return 0;
    if (m->writing_out) return VE_IO;       /* a call from inside write_out() that it must not make */
    m->writing_out = true;
    int r = m->wb->write_out((unsigned)(m - vol));
    m->writing_out = false;
    v = m;                                  /* the calls it made chose it, or should have */
    return r;
}

/* Behind every call that promises durability (fsync, sync, unmount). A volume that shut itself has dropped what was
 * not committed, and which files that touched is not recorded: every handle gets VE_IO from then on, also one that
 * never wrote, whatever the reason was. A volume that was read-only from the start has nothing to save.
 * The one transaction is always open. A failed commit can close it without shutting the volume. Nothing is
 * committed while data that was written earlier is still held back. */
static int commit(void)
{
    if (v->shut || senfs_error(v->fs)) {    /* a shut volume: the cache learns it from its failing writes */
        write_out();
        return VE_IO;
    }
    if (v->read_only) return 0;
    int e = write_out();
    if (e) return e;
    struct senfs_info in;
    senfs_stat(v->fs, &in);
    int r = in.tx_open ? senfs_sync(v->fs) : senfs_tx_begin(v->fs);
    if (!r) v->write_errors = 0;
    return r && senfs_error(v->fs) ? VE_IO : r;         /* it shut in this very commit */
}

/* Data that was written long ago cannot be placed: after a few tries the volume takes no more changes, as after
 * a failed commit, and shows its last commit. Nothing later may be committed without that data. */
#define WRITE_TRIES 3
static void delayed_write_failed(void)
{
    if (++v->write_errors < WRITE_TRIES) return;
    v->shut = VE_IO;
    senfs_tx_abort(v->fs);
    kprintf("[fs] senfs: the volume takes no more changes (written data could not be put on the disk); changes since "
            "the last commit are lost, reading still works\n");
}

/* A library call that answered SENFS_ERR_AGAIN changed nothing, or did a part that doing it again completes. */
#define RETRY(r, call) do {                                                             \
        (r) = (call);                                                                   \
        if ((r) == SENFS_ERR_AGAIN && !((r) = commit())) (r) = (call);                  \
    } while (0)

/* Is anything held back for the chosen volume? */
static bool holding(void)
{
    if (!v->wb) return false;
    struct senfs_info in;
    senfs_stat(v->fs, &in);
    return in.delayed_blocks;
}

/* The file's size and times may be newer in the cache. */
static void newer(struct senfs_attr *a)
{
    struct fsd_wb_attr c;
    if (!v->wb || (a->mode & SENFS_S_IFMT) != SENFS_S_IFREG || !v->wb->cached(number_of(a->ino), &c)) return;
    a->size = c.size;
    a->mtime = c.mtime;
    a->ctime = c.ctime;
}

/* ---- mount ---- */
/* The volume's UUID has to differ from other volumes, not to be secret. random_bytes() would wait for
 * hardware entropy, for ever on a machine that has none, so the clock stands in until there is some. */
static void new_uuid(uint8_t uuid[16])
{
    if (!random_get(uuid, 16)) return;
    uint64_t a = time_now_us(), b = platform_time_us();
    memcpy(uuid, &a, 8);
    memcpy(uuid + 8, &b, 8);
    kprintf("[fs] senfs: no random numbers yet, the volume ID is made from the clock\n");
}
static int attach_volume(void)
{
    struct senfs_mount_opts o = {
        .flags = (v->dev->flags & BLK_READONLY) ? SENFS_MOUNT_RDONLY : 0,
        .now = now_ns,
        .data_error = data_error,
    };
    if (v == &vol[0]) cache_sizes(&o);
    else {                                  /* three further volumes stay under 1.2 MiB together */
        o.cache_bytes = 256u << 10;
        o.dirty_bytes = 64u << 10;
        o.wbuf_bytes = 64u << 10;
    }
    int r = senfs_mount(&v->bdev, &mem, &o, &v->fs);
    if (r) { v->fs = NULL; mem_release(); return r; }
    v->reported_error = 0;
    v->reported_corrupt = false;
    v->write_errors = 0;
    v->shut = 0;
    struct senfs_info in;
    senfs_stat(v->fs, &in);
    v->read_only = in.read_only;
    if (v->read_only) {
        bool pending = false;
        senfs_needs_recovery(v->fs, &pending);
        kprintf("[fs] senfs: the volume is mounted read-only%s\n", pending ? "; it has unfinished deletions" : "");
        return 0;
    }
    r = senfs_tx_begin(v->fs);
    if (r) { senfs_unmount(v->fs); v->fs = NULL; mem_release(); return r; }
    r = senfs_recover(v->fs);                  /* finish what a crash interrupted; a failure leaves it for next time */
    if (r) kprintf("[fs] senfs: could not finish interrupted deletions (%d)\n", r);
    r = commit();
    if (r) kprintf("[fs] senfs: commit after mount failed (%d)\n", r);
    return 0;
}

/* FSD_NONE only for a disk that may be blank or foreign: the VFS formats it if it is entirely zero. A SenFS
 * volume that cannot be used returns an error, so it is never formatted by itself. */
/* A system with this in its image reads a grown volume: tools/disk-grow.py looks for it before growing a disk */
static const char reads_marker[] = "senfs-reads:grown";

int fsd_mount(const struct blockdev *d)
{
    v = &vol[0];
    int r = bd_attach(d);
    if (r) return r;
    struct senfs_probe_info p;
    r = senfs_probe(&v->bdev, &mem, &p);
    mem_release();
    if (r) return r;
    switch (p.kind) {
    case SENFS_PROBE_SENFS:
        return attach_volume();
    case SENFS_PROBE_DAMAGED:
        kprintf("[fs] senfs: this disk holds a SenFS volume with no usable superblock; try 'senfs repair' from a host\n");
        return SENFS_ERR_CORRUPT;
    case SENFS_PROBE_UNSUPPORTED:
        kprintf("[fs] senfs: this disk holds a SenFS volume of a newer version than this system understands (%s)\n",
                reads_marker);
        return SENFS_ERR_NOTSUP;
    default:
        return FSD_NONE;
    }
}

int fsd_identify(const struct blockdev *d, char *what, size_t n)
{
    v = &vol[0];
    int r = bd_attach(d);
    if (r) return r;
    struct senfs_probe_info p;
    r = senfs_probe(&v->bdev, &mem, &p);
    mem_release();
    if (r) return r;
    switch (p.kind) {
    case SENFS_PROBE_SENFS:
        ksnprintf(what, n, "a SenFS volume '%s' of %u MB", p.label, (unsigned)(p.total_blocks >> 8));
        return 1;
    case SENFS_PROBE_DAMAGED:
        strlcpy(what, "a damaged SenFS volume (a host may repair it: senfs repair)", n);
        return 1;
    case SENFS_PROBE_UNSUPPORTED:
        strlcpy(what, "a SenFS volume of a newer version than this system understands", n);
        return 1;
    default:
        return 0;
    }
}

int fsd_format(const struct blockdev *d)
{
    v = &vol[0];
    int r = bd_attach(d);
    if (r) return r;
    if (d->flags & BLK_READONLY) return VE_ROFS;
    struct senfs_mkfs_opts o = { .now = now_ns(NULL) };     /* empty label, data checksums on */
    new_uuid(o.uuid);
    r = senfs_mkfs(&v->bdev, &mem, &o);
    mem_release();
    return r ? r : attach_volume();
}

/* ---- check ---- */
#define SCRUB_REPORTS   16u                 /* problems named in the log; all of them are counted */
static struct senfs_scrub *scrub;
static struct volume *scrub_vol;
static unsigned scrub_reports;

static void scrub_report(void *ctx, const struct senfs_scrub_error *e)
{
    const struct volume *m = ctx;
    if (++scrub_reports > SCRUB_REPORTS) return;
    if (e->kind == SENFS_SCRUB_DATA)
        kprintf("[fs] senfs: check of %s: damaged data in %s at offset %u KB (disk block %u)\n", m->at_len ? m->at : "/",
                e->path ? e->path : "a deleted file", (unsigned)(e->offset >> 10), (unsigned)e->block);
    else
        kprintf("[fs] senfs: check of %s: damaged structure (disk block %u)\n", m->at_len ? m->at : "/", (unsigned)e->block);
}

void fsd_scrub_end(void)
{
    if (!scrub) return;
    senfs_scrub_end(scrub);
    scrub = NULL;
    scrub_vol = NULL;
}

int fsd_scrub_start(const char *at)
{
    if (scrub) return VE_BUSY;
    for (unsigned i = 0; i <= VFS_VOLUMES_MAX; i++) {
        if (!vol[i].fs || strcmp(i ? vol[i].at : "/", at)) continue;
        scrub_reports = 0;
        int r = senfs_scrub_start(vol[i].fs, scrub_report, &vol[i], &scrub);
        if (r) scrub = NULL;
        else scrub_vol = &vol[i];
        return r;
    }
    return VE_NOENT;
}

int fsd_scrub_step(unsigned budget, bool *done, struct vfs_scrub_stats *stats)
{
    if (!scrub) return VE_NOENT;
    v = scrub_vol;
    int r = senfs_scrub_step(scrub, budget, done);
    struct senfs_scrub_stats s;
    senfs_scrub_stats(scrub, &s);
    *stats = (struct vfs_scrub_stats){ s.nodes, s.data_blocks, s.bad_nodes, s.bad_data };
    return r;
}

/* The chosen volume: commit, let go of the library and flush the device */
static int detach(void)
{
    if (scrub_vol == v) fsd_scrub_end();
    int r = commit();
    senfs_unmount(v->fs);                   /* open files without a name are deleted at the next mount */
    v->fs = NULL;
    v->wb = NULL;
    mem_release();
    return v->dev->sync(v->dev) ? VE_IO : r;
}

int fsd_unmount(void)
{
    int r = 0;
    for (unsigned i = 0; i <= VFS_VOLUMES_MAX; i++) {      /* the root first: another drive may hang */
        v = &vol[i];
        if (v->fat) { fatvol_unmount(v->fat); v->fat = NULL; }
        if (!v->fs) continue;
        int e = detach();
        if (e && !r) r = e;
    }
    while (handles) { struct handle *h = handles; handles = h->next; kfree(h); }
    return r;
}

int fsd_volume_mount(const struct blockdev *d, const char *at)
{
    unsigned i = 1;
    while (i <= VFS_VOLUMES_MAX && in_use(&vol[i])) i++;
    if (i > VFS_VOLUMES_MAX || strlen(at) >= sizeof(vol[i].at)) return VE_NOMEM;
    v = &vol[i];
    *v = (struct volume){ 0 };
    int r = bd_attach(d);
    if (r) return r;
    struct senfs_probe_info p;
    r = senfs_probe(&v->bdev, &mem, &p);
    mem_release();
    if (r) return r;
    if (p.kind != SENFS_PROBE_SENFS) {
        struct fatvol *fat = fatvol_mount(d, &r);
        if (!fat) return r;
        v->at_len = strlcpy(v->at, at, sizeof(v->at));
        v->fat = fat;
        return 0;
    }
    v->at_len = strlcpy(v->at, at, sizeof(v->at));
    return attach_volume();
}

int fsd_volume_unmount(const char *at)
{
    for (unsigned i = 1; i <= VFS_VOLUMES_MAX; i++) {
        if (!in_use(&vol[i]) || strcmp(vol[i].at, at)) continue;
        for (const struct handle *h = handles; h; h = h->next)
            if (h->vol == &vol[i]) return VE_BUSY;
        v = &vol[i];
        if (v->fat) {
            fatvol_unmount(v->fat);
            v->fat = NULL;
            return 0;
        }
        int r = detach();
        if (r) kprintf("[fs] senfs: %s: the last changes could not be written (%d)\n", at, r);
        return r;
    }
    return VE_INVAL;
}

/* A shut volume stays in service for reading: the library refuses changes by itself */
bool fsd_failed(void) { return vol[0].fs && (vol[0].shut || senfs_error(vol[0].fs)); }

bool fsd_broken(void)
{
    for (unsigned i = 0; i <= VFS_VOLUMES_MAX; i++) {
        v = &vol[i];
        report_state();
    }
    return false;
}

int fsd_sync(void)
{
    int r = 0;
    for (unsigned i = 0; i <= VFS_VOLUMES_MAX; i++) {
        v = &vol[i];
        if (!v->fs) continue;
        int e = commit();
        if (e && !r) r = e;
    }
    return r;
}

/* Called by the VFS about every 5 seconds. A commit with nothing to do writes nothing. */
void fsd_periodic(unsigned volume)
{
    if (volume > VFS_VOLUMES_MAX) return;
    v = &vol[volume];
    if (!v->fs || writable()) return;
    int r = commit();
    if (r) report_commit_failure(r);
    else v->said_commit_failed = false;
    report_state();
}

/* The space of the chosen volume `v` */
static int volume_space(uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    if (v->fat) {
        fatvol_statfs(v->fat, block_size, blocks, used);
        return 0;
    }
    struct senfs_info in;
    senfs_stat(v->fs, &in);
    *block_size = SECTOR_BLOCK;
    /* `used` is what is really allocated, and `blocks` is that plus what a write can still take. What SenFS holds
     * back (the deletion reserve, the margin for metadata to come, the bound on the next commits) is in neither,
     * so that an empty volume does not look used; the total therefore grows a little as the volume fills. */
    *used = in.total_blocks - in.free_blocks;
    *blocks = *used + in.avail_blocks;
    return 0;
}

int fsd_statfs(const char *path, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    route_path(path);
    return volume_space(block_size, blocks, used);
}

int fsd_fstatfs(void *file, uint32_t *block_size, uint64_t *blocks, uint64_t *used)
{
    route_handle(file);
    return volume_space(block_size, blocks, used);
}

/* ---- paths ---- */

/* The inode of the first len bytes of a normalised absolute path */
static int walk(const char *path, size_t len, uint64_t *ino)
{
    uint64_t at = SENFS_ROOT_INO;
    size_t i = 0;
    while (i < len) {
        if (path[i] == '/') { i++; continue; }
        size_t n = 1;
        while (i + n < len && path[i + n] != '/') n++;
        int r = senfs_lookup(v->fs, at, path + i, n, &at);
        if (r) return r;
        i += n;
    }
    *ino = at;
    return 0;
}

/* The directory that holds the last name of path, and that name. VE_INVAL for "/". */
static int split(const char *path, uint64_t *dir, const char **name, size_t *len)
{
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return VE_INVAL;
    *name = slash + 1;
    *len = strlen(slash + 1);
    return walk(path, (size_t)(slash - path), dir);
}

static int lookup_attr(const char *path, struct senfs_attr *a)
{
    uint64_t ino;
    int r = walk(path, strlen(path), &ino);
    return r ? r : senfs_getattr(v->fs, ino, a);
}

static void fill_info(const struct senfs_attr *from, struct fsd_info *info)
{
    struct senfs_attr copy = *from, *a = &copy;
    newer(a);
    memset(info, 0, sizeof(*info));
    info->dir = (a->mode & SENFS_S_IFMT) == SENFS_S_IFDIR;
    info->link = (a->mode & SENFS_S_IFMT) == SENFS_S_IFLNK;
    info->fifo = (a->mode & SENFS_S_IFMT) == SENFS_S_IFIFO;
    info->sock = (a->mode & SENFS_S_IFMT) == SENFS_S_IFSOCK;
    info->size = info->dir ? 0 : a->size;
    info->ino = number_of(a->ino);
    info->uid = (uint16_t)a->uid;
    info->gid = (uint16_t)a->gid;
    info->mode = (uint16_t)(a->mode & 01777);
    info->atime = a->atime / 1000000000;
    info->mtime = a->mtime / 1000000000;
    info->ctime = a->ctime / 1000000000;
    info->nlink = info->dir ? 0 : a->nlink;   /* a folder says 1: unknown to a program that counts subfolders */
}

static void fat_fill(const struct fatread_node *n, struct fsd_info *info)
{
    fatvol_info(n, info);
    info->ino = number_of(info->ino);
}

int fsd_stat(const char *path, struct fsd_info *info)
{
    path = route_path(path);
    if (v->fat) {
        struct fatread_node n;
        int r = fatread_lookup(&v->fat->f, path, &n);
        if (!r) fat_fill(&n, info);
        return r;
    }
    struct senfs_attr a;
    int r = lookup_attr(path, &a);
    if (!r) fill_info(&a, info);
    return r;
}

int fsd_readlink(const char *path, char *buf, size_t cap)
{
    path = route_path(path);
    struct senfs_attr a;
    size_t len = 0;
    if (v->fat) return VE_INVAL;
    int r = lookup_attr(path, &a);
    if (r) return r;
    if ((a.mode & SENFS_S_IFMT) != SENFS_S_IFLNK) return VE_INVAL;
    if (a.size >= cap) return VE_NAMETOOLONG;
    r = senfs_readlink(v->fs, a.ino, buf, cap, &len);
    if (r) return r;
    if (len >= cap) return VE_IO;               /* the target does not have the length of its inode */
    buf[len] = 0;
    return (int)len;
}

int fsd_setmeta(const char *path, uint16_t uid, uint16_t gid, uint16_t mode)
{
    path = route_path(path);
    uint64_t ino;
    int r = writable();
    if (!r) r = walk(path, strlen(path), &ino);
    struct senfs_attr a;
    if (!r) r = senfs_getattr(v->fs, ino, &a);
    if (r) return r;
    bool link = (a.mode & SENFS_S_IFMT) == SENFS_S_IFLNK;
    if (link && mode != (a.mode & 07777)) return VE_LOOP;           /* a link keeps its mode; its owner may change */
    a = (struct senfs_attr){ .uid = uid, .gid = gid, .mode = mode };
    RETRY(r, senfs_setattr(v->fs, ino, (link ? 0 : SENFS_SET_MODE) | SENFS_SET_UID | SENFS_SET_GID, &a));
    return r;
}

/* atime and mtime in nanoseconds since 1970; NULL keeps a time. The library moves ctime. */
static int set_times(uint64_t ino, const int64_t *atime_ns, const int64_t *mtime_ns)
{
    if (v->fat) return VE_ROFS;
    if (senfs_error(v->fs)) return VE_IO;
    if (v->read_only) return VE_ROFS;
    struct senfs_attr a = { .atime = atime_ns ? *atime_ns : 0, .mtime = mtime_ns ? *mtime_ns : 0 };
    int r;
    RETRY(r, senfs_setattr(v->fs, ino, (atime_ns ? SENFS_SET_ATIME : 0) | (mtime_ns ? SENFS_SET_MTIME : 0), &a));
    return r && senfs_error(v->fs) ? VE_IO : r;
}

int fsd_set_times(const char *path, const int64_t *atime_ns, const int64_t *mtime_ns)
{
    if (!atime_ns && !mtime_ns) return 0;       /* the library would still move ctime */
    path = route_path(path);
    if (v->fat) return VE_ROFS;
    uint64_t ino;
    int r = walk(path, strlen(path), &ino);     /* a symbolic link's own times: the VFS has followed the path */
    return r ? r : set_times(ino, atime_ns, mtime_ns);
}

int fsd_fset_times(void *file, const int64_t *atime_ns, const int64_t *mtime_ns)
{
    if (!atime_ns && !mtime_ns) return 0;
    struct handle *h = route_handle(file);
    return set_times(h->ino, atime_ns, mtime_ns);
}

/* ---- open handles ---- */
static bool is_open(uint64_t ino)
{
    for (struct handle *h = handles; h; h = h->next)
        if (h->vol == v && h->ino == ino) return true;
    return false;
}

static struct handle *handle_new(uint64_t ino, int flags)
{
    struct handle *h = kmalloc_owner(sizeof(*h), OWNER_KERNEL);
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    h->vol = v;
    h->ino = ino;
    h->flags = flags;
    h->next = handles;
    handles = h;
    return h;
}

/* Free an inode of the chosen volume that has no name and no handle */
static void reap(uint64_t ino)
{
    struct senfs_attr a;
    if (is_open(ino) || writable() || senfs_getattr(v->fs, ino, &a) || a.nlink) return;
    int r;
    RETRY(r, senfs_reap(v->fs, ino));
    if (r) kprintf("[fs] senfs: could not free a deleted file (%d); the next mount does it\n", r);
}

/* Frees the handle; the last one of an inode without a name takes the inode with it */
static void handle_drop(struct handle *h)
{
    uint64_t ino = h->ino;
    for (struct handle **p = &handles; *p; p = &(*p)->next)
        if (*p == h) { *p = h->next; break; }
    kfree(h);
    reap(ino);
}

/* ---- names ---- */
static int create_with(const char *path, uint32_t type, const struct fsd_new *as, const char *target, uint64_t *ino)
{
    uint64_t dir;
    const char *name;
    size_t len;
    int r = writable();
    if (!r) r = split(path, &dir, &name, &len);
    if (r) return r;
    /* owner and mode go into the inode that is created: the library may commit between any two calls */
    struct senfs_attr init = { .mode = type | as->mode, .uid = as->uid, .gid = as->gid };
    RETRY(r, senfs_create(v->fs, dir, name, len, &init, target, target ? strlen(target) : 0, ino));
    return r;
}

static int create(const char *path, uint32_t type, const struct fsd_new *as, uint64_t *ino)
{
    return create_with(path, type, as, NULL, ino);
}

int fsd_mkdir(const char *path, const struct fsd_new *as)
{
    path = route_path(path);
    if (!path[1]) return VE_EXIST;
    uint64_t ino;
    return create(path, SENFS_S_IFDIR, as, &ino);
}

static int mknode(const char *path, uint32_t type, const struct fsd_new *as)
{
    path = route_path(path);
    if (!path[1]) return VE_EXIST;
    uint64_t ino;
    return create(path, type, as, &ino);
}

int fsd_mkfifo(const char *path, const struct fsd_new *as) { return mknode(path, SENFS_S_IFIFO, as); }
int fsd_mksock(const char *path, const struct fsd_new *as) { return mknode(path, SENFS_S_IFSOCK, as); }

int fsd_symlink(const char *path, const char *target, const struct fsd_new *as)
{
    path = route_path(path);
    if (!path[1]) return VE_EXIST;
    if (!*target || strlen(target) > SENFS_SYMLINK_MAX) return !*target ? VE_NOENT : VE_NAMETOOLONG;
    uint64_t ino;
    return create_with(path, SENFS_S_IFLNK, as, target, &ino);
}

int fsd_remove(const char *path)
{
    if (holds_mount(path)) return VE_BUSY;
    path = route_path(path);
    uint64_t dir, ino;
    const char *name;
    size_t len;
    struct senfs_attr a;
    int r = writable();
    if (!r) r = split(path, &dir, &name, &len);
    if (!r) r = senfs_lookup(v->fs, dir, name, len, &ino);
    if (!r) r = senfs_getattr(v->fs, ino, &a);
    if (r) return r;
    if ((a.mode & SENFS_S_IFMT) == SENFS_S_IFDIR) {
        RETRY(r, senfs_rmdir(v->fs, dir, name, len));
        return r;
    }
    /* While data is held back the library cannot finish the deletion by itself and would not say so: keep the
     * inode and free it here, where it can be repeated. */
    bool later = holding();
    RETRY(r, senfs_unlink(v->fs, dir, name, len, later || is_open(ino) ? SENFS_KEEP_OPEN : 0));
    if (!r && later) reap(ino);
    return r;
}

int fsd_rename(const char *from, const char *to)
{
    if (holds_mount(from) || holds_mount(to)) return VE_BUSY;
    from = route_path(from);
    const struct volume *source = v;
    to = route_path(to);
    if (v != source) return VE_XDEV;
    uint64_t from_dir, to_dir, target;
    const char *from_name, *to_name;
    size_t from_len, to_len;
    int r = writable();
    if (!r) r = split(from, &from_dir, &from_name, &from_len);
    if (!r) r = split(to, &to_dir, &to_name, &to_len);
    if (r) return r;
    r = senfs_lookup(v->fs, to_dir, to_name, to_len, &target);
    if (r && r != VE_NOENT) return r;
    bool replaced = !r, later = holding();                  /* as in fsd_remove() */
    uint32_t flags = replaced && (later || is_open(target)) ? SENFS_KEEP_OPEN : 0;
    RETRY(r, senfs_rename(v->fs, from_dir, from_name, from_len, to_dir, to_name, to_len, flags));
    if (!r && replaced && later) reap(target);              /* does nothing if it still has a name */
    return r;
}

int fsd_link(const char *from, const char *to)
{
    if (holds_mount(to)) return VE_BUSY;
    from = route_path(from);
    const struct volume *source = v;
    to = route_path(to);
    if (v != source) return VE_XDEV;
    uint64_t from_dir, to_dir, ino;
    const char *from_name, *to_name;
    size_t from_len, to_len;
    int r = writable();
    if (!r) r = split(from, &from_dir, &from_name, &from_len);
    if (!r) r = split(to, &to_dir, &to_name, &to_len);
    if (!r) r = senfs_lookup(v->fs, from_dir, from_name, from_len, &ino);
    if (r) return r;
    RETRY(r, senfs_link(v->fs, ino, to_dir, to_name, to_len));    /* refuses a folder, VE_EXIST for a name in use */
    return r;
}

/* ---- files ---- */
static int fat_open(void **file, const char *path, int flags)
{
    struct fatread_node n;
    int r = fatread_lookup(&v->fat->f, path, &n);
    if (flags & (VO_WRITE | VO_TRUNC) || (r == VE_NOENT && (flags & VO_CREAT))) return VE_ROFS;
    if (r) return r;
    if (n.dir) return VE_ISDIR;
    struct handle *h = handle_new(n.id, flags);
    if (!h) return VE_NOMEM;
    h->node = n;
    fatread_start(&h->fat.file, &n);
    *file = h;
    return 0;
}

int fsd_open(void **file, const char *path, int flags, const struct fsd_new *as)
{
    path = route_path(path);
    if (v->fat) return fat_open(file, path, flags);
    struct senfs_attr a;
    uint64_t ino;
    if ((flags & (VO_WRITE | VO_TRUNC)) && writable()) return writable();
    int r = lookup_attr(path, &a);
    if (r == VE_NOENT && (flags & VO_CREAT)) {
        r = create(path, SENFS_S_IFREG, as, &ino);
        if (!r) r = senfs_getattr(v->fs, ino, &a);
    }
    if (r) return r;
    if ((a.mode & SENFS_S_IFMT) == SENFS_S_IFDIR) return VE_ISDIR;
    if ((a.mode & SENFS_S_IFMT) == SENFS_S_IFLNK) return VE_LOOP;
    if ((a.mode & SENFS_S_IFMT) != SENFS_S_IFREG) return VE_INVAL;     /* a pipe, or a device or socket made on a host */
    struct handle *h = handle_new(a.ino, flags);
    if (!h) return VE_NOMEM;
    if ((flags & VO_TRUNC) && a.size) {
        struct senfs_attr zero = { .size = 0 };
        RETRY(r, senfs_setattr(v->fs, a.ino, SENFS_SET_SIZE, &zero));
        if (r) { handle_drop(h); return r; }
    }
    *file = h;
    return 0;
}

int fsd_close(void *file)
{
    handle_drop(route_handle(file));
    return 0;                               /* nothing is committed here: see the top of the file */
}

int fsd_read(void *file, void *buf, uint32_t n)
{
    struct handle *h = route_handle(file);
    if (!(h->flags & VO_READ)) return VE_BADF;
    if (n > INT32_MAX) n = INT32_MAX;
    if (v->fat) {
        int r = fatread_read(&v->fat->f, &h->fat.file, h->pos, buf, n);
        if (r > 0) h->pos += (unsigned)r;
        return r;
    }
    size_t got = 0;
    int r = senfs_read(v->fs, h->ino, h->pos, buf, n, &got);
    if (r) return r;
    h->pos += got;
    return (int)got;
}

int fsd_write(void *file, const void *buf, uint32_t n)
{
    struct handle *h = route_handle(file);
    if (!(h->flags & VO_WRITE)) return VE_BADF;
    int r = writable();
    if (r) return r;
    if (h->flags & VO_APPEND) {
        struct senfs_attr a;
        r = senfs_getattr(v->fs, h->ino, &a);
        if (r) return r;
        newer(&a);
        h->pos = a.size;
    }
    if (n > INT32_MAX) n = INT32_MAX;
    uint32_t done = 0;
    while (done < n) {
        uint32_t c = n - done < WRITE_CHUNK ? n - done : WRITE_CHUNK;
        RETRY(r, senfs_write(v->fs, h->ino, h->pos, (const uint8_t *)buf + done, c));
        if (r) return done ? (int)done : r;
        h->pos += c;
        done += c;
    }
    return (int)done;
}

int fsd_seek(void *file, int64_t off, int whence, uint64_t *pos)
{
    struct handle *h = route_handle(file);
    int64_t from = 0;
    if (whence == VS_CUR) {
        from = (int64_t)h->pos;
    } else if (whence == VS_END && v->fat) {
        from = (int64_t)h->node.size;
    } else if (whence == VS_END) {
        struct senfs_attr a;
        int r = senfs_getattr(v->fs, h->ino, &a);
        if (r) return r;
        newer(&a);
        from = (int64_t)a.size;
    } else if (whence != VS_SET) {
        return VE_INVAL;
    }
    if (off < -from || off > (int64_t)SENFS_MAX_FILE_SIZE - from) return VE_INVAL;
    h->pos = (uint64_t)(from + off);
    *pos = h->pos;
    return 0;
}

int fsd_fstat(void *file, struct fsd_info *info)
{
    struct senfs_attr a;
    struct handle *h = route_handle(file);                 /* sets v: before the call that reads it */
    if (v->fat) {
        fat_fill(&h->node, info);
        return 0;
    }
    int r = senfs_getattr(v->fs, h->ino, &a);
    if (!r) fill_info(&a, info);
    return r;
}

int fsd_fchown(void *file, uint16_t uid, uint16_t gid)
{
    struct handle *h = route_handle(file);
    int r = writable();
    if (r) return r;
    struct senfs_attr a = { .uid = uid, .gid = gid };
    RETRY(r, senfs_setattr(v->fs, h->ino, SENFS_SET_UID | SENFS_SET_GID, &a));
    return r;
}

bool fsd_handle_meta(void) { return true; }

int fsd_fchmod(void *file, uint16_t mode)
{
    struct handle *h = route_handle(file);
    int r = writable();
    if (r) return r;
    struct senfs_attr a = { .mode = mode };
    RETRY(r, senfs_setattr(v->fs, h->ino, SENFS_SET_MODE, &a));
    return r;
}

int fsd_truncate(void *file, uint64_t size)
{
    struct handle *h = route_handle(file);
    if (!(h->flags & VO_WRITE)) return VE_BADF;
    if (size > SENFS_MAX_FILE_SIZE) return SENFS_ERR_FBIG;
    int r = writable();
    if (r) return r;
    struct senfs_attr a = { .size = size };
    RETRY(r, senfs_setattr(v->fs, h->ino, SENFS_SET_SIZE, &a));
    return r;
}

int fsd_fsync(void *file)
{
    route_handle(file);
    if (v->fat) return 0;                   /* nothing was ever written */
    return commit();                        /* a commit makes everything durable, this file included */
}

int fsd_fsyncdir(void *dir)
{
    route_handle(dir);
    if (v->fat) return 0;
    return commit();                        /* as fsd_fsync(): there is no smaller commit than the volume's */
}

/* ---- mapped files ---- */
uint64_t fsd_file_id(void *file)
{
    struct handle *h = route_handle(file);
    return v->fat ? 0 : number_of(h->ino);  /* 0: not mapped and not cached */
}

int fsd_map_open(void **map, void *file)
{
    uint64_t ino = route_handle(file)->ino;
    if (v->fat) return VE_NODEV;
    struct handle *h = handle_new(ino, VO_READ);
    if (!h) return VE_NOMEM;
    *map = h;
    return 0;
}

int fsd_pread(void *map, uint64_t off, void *buf, uint32_t n)
{
    size_t got = 0;
    uint64_t ino = route_handle(map)->ino;
    int r = senfs_read(v->fs, ino, off, buf, n, &got);
    return r ? r : (int)got;
}

int fsd_pwrite(void *map, uint64_t off, const void *buf, uint32_t n)
{
    uint64_t ino = route_handle(map)->ino;
    int r = writable();
    if (!r) RETRY(r, senfs_write(v->fs, ino, off, buf, n));
    return r;
}

int fsd_clone(void *dst, uint64_t dst_off, void *src, uint64_t src_off, uint64_t len)
{
    const struct handle *from = src, *to = dst;
    if (from->vol != to->vol) return VE_NOTSUP;
    route_handle(dst);
    int r = writable();
    if (!r) RETRY(r, senfs_clone_range(v->fs, from->ino, src_off, to->ino, dst_off, len));
    return r;
}

bool fsd_linked(void *map)
{
    struct senfs_attr a;
    uint64_t ino = route_handle(map)->ino;
    return !senfs_getattr(v->fs, ino, &a) && a.nlink;
}

/* ---- delayed writes (fs/fsd_wb.h) ---- */
int fsd_wb_volume_at(const char *at)
{
    for (unsigned i = 0; i <= VFS_VOLUMES_MAX; i++)
        if (vol[i].fs && !strcmp(i ? vol[i].at : "/", at)) return (int)i;
    return -1;
}

unsigned fsd_wb_volume_of(void *file) { return (unsigned)(((struct handle *)file)->vol - vol); }

bool fsd_wb_attach(unsigned volume, const struct fsd_wb_host *host)
{
    if (volume > VFS_VOLUMES_MAX) return false;
    v = &vol[volume];
    if (host && (!v->fs || writable() || v->dev->flags & BLK_RAM)) return false;
    v->wb = host;
    return true;
}

int fsd_wb_reserve(unsigned volume, uint32_t blocks, uint32_t nodes)
{
    struct senfs *fs = volume <= VFS_VOLUMES_MAX && !vol[volume].shut ? vol[volume].fs : NULL;
    return !fs || senfs_delayed_reserve(fs, blocks, nodes) ? VE_NOSPC : 0;
}

void fsd_wb_release(unsigned volume, uint32_t blocks, uint32_t nodes)
{
    if (volume <= VFS_VOLUMES_MAX && vol[volume].fs) senfs_delayed_release(vol[volume].fs, blocks, nodes);
}

int fsd_wb_write(void *map, uint64_t off, const void *buf, uint32_t len, uint32_t blocks, uint32_t nodes,
                 int64_t mtime, int64_t ctime, bool *held)
{
    *held = false;
    struct handle *h = route_handle(map);
    int r = v->fs ? writable() : VE_IO;
    if (r) return r;
    senfs_delayed_release(v->fs, blocks, nodes);
    r = senfs_write_delayed(v->fs, h->ino, off, buf, len, mtime, ctime);
    if (r == SENFS_ERR_IO && !senfs_error(v->fs)) delayed_write_failed();
    if (r) *held = !writable() && !senfs_delayed_reserve(v->fs, blocks, nodes);
    report_state();
    return r;
}

int64_t fsd_wb_now(void) { return now_ns(NULL); }

bool fsd_wb_other_handle(void *map)
{
    const struct handle *m = map;
    for (const struct handle *h = handles; h; h = h->next)
        if (h != m && h->vol == m->vol && h->ino == m->ino) return true;
    return false;
}

void fsd_wb_speed(unsigned volume, uint32_t *kb_per_s, uint32_t *flush_us)
{
    bool there = volume <= VFS_VOLUMES_MAX && vol[volume].fs;
    *kb_per_s = there ? vol[volume].kb_per_s : 0;
    *flush_us = there ? vol[volume].flush_us : 0;
}

/* ---- directories ---- */
int fsd_opendir(void **dir, const char *path)
{
    path = route_path(path);
    if (v->fat) {
        struct fatread_node n;
        int r = fatread_lookup(&v->fat->f, path, &n);
        if (r) return r;
        if (!n.dir) return VE_NOTDIR;
        struct handle *h = handle_new(n.id, 0);
        if (!h) return VE_NOMEM;
        h->node = n;
        fatread_rewind(&h->fat.dir, &n);
        *dir = h;
        return 0;
    }
    struct senfs_attr a;
    int r = lookup_attr(path, &a);
    if (r) return r;
    if ((a.mode & SENFS_S_IFMT) != SENFS_S_IFDIR) return VE_NOTDIR;
    struct handle *h = handle_new(a.ino, 0);
    if (!h) return VE_NOMEM;
    *dir = h;
    return 0;
}

int fsd_readdir(void *dir, char *name, struct fsd_info *info)
{
    struct handle *h = route_handle(dir);
    if (v->fat) {
        struct fatread_node n;
        int r = fatread_next(&v->fat->f, &h->fat.dir, name, &n);     /* FATREAD_NAME_CAP is VNAME_MAX */
        if (r == 1) fat_fill(&n, info);
        return r;
    }
    struct senfs_dirent e;                  /* about 270 bytes of stack */
    for (;;) {
        int r = senfs_readdir(v->fs, h->ino, &h->cur, &e);
        if (r == VE_NOENT) return 0;        /* the end, or the directory was removed meanwhile */
        if (r) return r;
        if (e.name_len >= VNAME_MAX) {      /* only the host tool can make one: never show it shortened */
            kprintf("[fs] senfs: a name longer than %u bytes is not listed\n", (unsigned)(VNAME_MAX - 1));
            continue;
        }
        struct senfs_attr a;
        r = senfs_getattr(v->fs, e.ino, &a);
        if (r) return r;
        strlcpy(name, e.name, VNAME_MAX);
        fill_info(&a, info);
        return 1;
    }
}

int fsd_closedir(void *dir)
{
    handle_drop(route_handle(dir));
    return 0;
}
