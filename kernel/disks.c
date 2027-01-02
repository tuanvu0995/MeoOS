/* The disks of the machine (include/disks.h, docs/system/disks-design.md). Every disk is read-only here; the one path
 * to a driver's write function is job_write(), inside the one disk job and its declared ranges.
 *
 * Two kinds of lock. 'table' guards the list itself and is never held across a driver call, so that a driver may
 * remove a disk while it holds locks of its own. Each entry's 'io' is held around a driver call. */
#include "kernel.h"
#include "ksync.h"
#include "disks.h"
#include "disk_service.h"
#include "diskguard.h"
#include "diskreport.h"
#include "installwrite.h"
#include "confirm.h"
#include "session.h"
#include "disk_abi.h"
#include "vfs.h"

/* The version of a kernel that may write internal disks carries these marks: tools/c3update.py refuses to make an
 * update package of it. The two flags are two policies over one write path, and neither grants the other's. */
#ifdef DISK_INTERNAL_GRANT
#define INTERNAL_GRANT  true            /* docs/system/disks-design.md 6.2: the installer */
#else
#define INTERNAL_GRANT  false
#endif
#ifdef DISK_INTERNAL_ERASE
#define INTERNAL_ERASE  true            /* docs/system/disks-design.md 6.3: the Disks app, on a virtual machine only */
#else
#define INTERNAL_ERASE  false
#endif
#if defined(DISK_INTERNAL_GRANT) && defined(DISK_INTERNAL_ERASE)
static const char build_mark[] = "+disk-grant +disk-erase: this kernel can write and erase an internal disk";
#elif defined(DISK_INTERNAL_GRANT)
static const char build_mark[] = "+disk-grant: this kernel can write an internal disk";
#elif defined(DISK_INTERNAL_ERASE)
static const char build_mark[] = "+disk-erase: this kernel can erase an internal disk";
#endif

struct entry {
    struct disk d;
    struct blockdev view;
    struct rmutex io;
    uint32_t id, change;
    volatile bool gone;
    unsigned volumes;                   /* mounted volumes on it */
    bool ejected;                       /* disk_set_ejected() */
};

/* An entry is never freed and never used for a second disk: a view handed out stays what it was. */
static struct entry *table_[DISKS_MAX];
static uint32_t last_id;
static struct rmutex table = RMUTEX_INIT;

/* The GPT disk GUID this system was started from: the boot loader's, else the system disk's as read at boot.
 * Remembered, so that the disk is known again after it was unplugged and plugged back in. */
static struct { bool loader, known; uint8_t guid[16]; } booted;

static struct entry *find(uint32_t id)
{
    for (unsigned i = 0; i < DISKS_MAX; i++)
        if (table_[i] && table_[i]->id == id) return table_[i];
    return NULL;
}

static bool inside(uint64_t sectors, uint64_t first, uint64_t count) { return count && first < sectors && count <= sectors - first; }

static int view_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    struct entry *e = dev->ctx;
    if (count > dev->max_count || !inside(dev->sectors, sector, count)) return BLK_EINVAL;
    rmutex_lock(&e->io);
    int r = e->gone ? BLK_ENODEV : e->d.read(e->d.ctx, sector, buf, count);
    rmutex_unlock(&e->io);
    return r;
}

static int view_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    (void)dev; (void)sector; (void)buf; (void)count;
    return BLK_EROFS;
}

static int view_sync(const struct blockdev *dev) { (void)dev; return 0; }

uint32_t disk_add(const struct disk *d)
{
    struct entry *e = kmalloc_owner(sizeof(*e), OWNER_KERNEL);
    if (!e) return 0;
    *e = (struct entry){ .d = *d };
    rmutex_init(&e->io);
    e->view = (struct blockdev){ .read = view_read, .write = view_write, .sync = view_sync,
                                 .sector_size = d->sector_size, .max_count = 65536u / d->sector_size,
                                 .sectors = d->sectors, .ctx = e,
                                 .flags = BLK_READONLY | (d->flags & DISK_F_REMOVABLE ? BLK_REMOVABLE : 0) };
    uint32_t id = 0;
    rmutex_lock(&table);
    for (unsigned i = 0; i < DISKS_MAX && !id; i++)
        if (!table_[i] || table_[i]->gone) {
            id = e->id = ++last_id;
            table_[i] = e;              /* the entry of a disk that left stays allocated for its views */
        }
    rmutex_unlock(&table);
    if (!id) {
        kprintf("[disks] more than %u disks: the rest are not listed\n", DISKS_MAX);
        kfree(e);
    } else vfs_disk_event(id, true);
    return id;
}

void disk_remove(uint32_t id)
{
    rmutex_lock(&table);
    struct entry *e = find(id);
    bool leaves = e && !e->gone;
    if (leaves) e->gone = true;
    rmutex_unlock(&table);
    if (!leaves) return;
    vfs_disk_event(id, false);
    disk_mounts_left();
}

void disk_set_flags(uint32_t id, uint32_t flags)
{
    rmutex_lock(&table);
    struct entry *e = find(id);
    if (e) e->d.flags |= flags;
    rmutex_unlock(&table);
}

void disk_text(char *out, const uint8_t *in, unsigned len, bool swapped)
{
    unsigned n = 0;
    for (unsigned i = 0; i < len; i++) {
        uint8_t c = in[swapped ? i ^ 1 : i];
        if (!n && (c == ' ' || !c)) continue;
        out[n++] = c >= 32 && c < 127 ? (char)c : c ? '?' : ' ';
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}

static void fill(const struct entry *e, struct disk_info *out)
{
    *out = (struct disk_info){ .id = e->id, .change = e->change, .bus = e->d.bus, .sector_size = e->d.sector_size,
                               .sectors = e->d.sectors, .flags = e->d.flags,
                               .ejected = e->ejected };
    memcpy(out->model, e->d.model, sizeof(out->model));
    memcpy(out->serial, e->d.serial, sizeof(out->serial));
}

int disk_info_at(unsigned n, struct disk_info *out)
{
    int r = -19;
    rmutex_lock(&table);
    for (unsigned i = 0; i < DISKS_MAX; i++)
        if (table_[i] && !table_[i]->gone && !n--) {
            fill(table_[i], out);
            r = 0;
            break;
        }
    rmutex_unlock(&table);
    return r;
}

int disk_info_get(uint32_t id, struct disk_info *out)
{
    rmutex_lock(&table);
    struct entry *e = find(id);
    int r = e && !e->gone ? 0 : -19;
    if (!r) fill(e, out);
    rmutex_unlock(&table);
    return r;
}

const struct blockdev *disk_view(uint32_t id)
{
    rmutex_lock(&table);
    struct entry *e = find(id);
    const struct blockdev *view = e && !e->gone ? &e->view : NULL;
    rmutex_unlock(&table);
    return view;
}

static struct entry *present(uint32_t id)
{
    rmutex_lock(&table);
    struct entry *e = find(id);
    if (e && e->gone) e = NULL;
    rmutex_unlock(&table);
    return e;
}

static int entry_read(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
    const struct blockdev *view = ctx;
    return view->read(view, lba, buf, count);
}

static struct gpt_io io_of(const struct entry *e)
{
    return (struct gpt_io){ .read = entry_read, .ctx = (void *)&e->view, .sector_size = e->view.sector_size,
                            .sectors = e->view.sectors };
}

/* True where the machine is known to be virtual. A platform that cannot tell provides nothing. */
bool __attribute__((weak)) platform_is_virtual(void) { return false; }

void disks_boot_guid(const uint8_t *guid)
{
    if (!guid) return;
    memcpy(booted.guid, guid, sizeof(booted.guid));
    booted.loader = booted.known = true;
}

/* The GPT disk GUID of a listed disk; false: it has no table that can be read */
static bool table_guid(const struct entry *e, uint8_t guid[16])
{
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    void *buf = kmalloc_owner(GPT_SECTOR_MAX, OWNER_KERNEL);
    bool ok = false;
    if (t && buf) {
        struct gpt_io io = io_of(e);
        ok = gpt_read(&io, t, buf) == GPT_OK;
        if (ok) memcpy(guid, t->disk_guid, 16);
    }
    kfree(buf);
    kfree(t);
    return ok;
}

/* Which listed disk the system runs from (guard_system_disk()): its id, or 0: not certain */
static uint32_t system_disk(void)
{
    struct guard_disk_id d[DISKS_MAX];
    struct entry *e[DISKS_MAX];
    unsigned n = 0;
    rmutex_lock(&table);
    for (unsigned i = 0; i < DISKS_MAX; i++)
        if (table_[i] && !table_[i]->gone) e[n++] = table_[i];
    rmutex_unlock(&table);              /* entries are never freed; the reads are made without the lock */
    for (unsigned i = 0; i < n; i++) {
        d[i] = (struct guard_disk_id){ .system = e[i]->d.flags & DISK_F_SYSTEM };
        d[i].has_guid = table_guid(e[i], d[i].guid);
    }
    int at = guard_system_disk(d, n, booted.loader ? booted.guid : NULL);
    return at < 0 ? 0 : e[at]->id;
}

/* The C3_LOCK_* that protects the running system beyond the flags of its own disk, or C3_LOCK_NONE */
static uint8_t identity_lock(const struct entry *e)
{
    uint8_t guid[16];
    if (booted.known && !(e->d.flags & DISK_F_SYSTEM) && table_guid(e, guid) && !memcmp(guid, booted.guid, 16))
        return C3_LOCK_TWIN;
    if (!(e->d.flags & DISK_F_REMOVABLE) && !system_disk()) return C3_LOCK_NO_SYSTEM;
    return C3_LOCK_NONE;
}

/* The Disks system app is the caller (proc/sys_disk.c). Without user processes nobody is. */
bool __attribute__((weak)) disk_caller_is_disks_app(void) { return false; }

/* May the calling task erase internal disks at all: this build, a virtual machine and the Disks app */
static bool internal_erase_open(void)
{
    return INTERNAL_ERASE && platform_is_virtual() && disk_caller_is_disks_app();
}

void disks_init(void)
{
    static const char *const bus[] = { "virtio", "USB", "NVMe", "SATA" };
    struct disk_info d;
#if defined(DISK_INTERNAL_GRANT) || defined(DISK_INTERNAL_ERASE)
    kprintf("[disks] %s\n", build_mark);
#endif
    for (unsigned n = 0; !disk_info_at(n, &d); n++)
        kprintf("[disks] disk%u: %s \"%s\", %u MB%s%s\n", n, bus[d.bus], d.model,
                (unsigned)(d.sectors * d.sector_size >> 20), d.flags & DISK_F_REMOVABLE ? ", external" : "",
                d.flags & DISK_F_SYSTEM ? ", system disk" : "");
    for (unsigned n = 0; !booted.known && !disk_info_at(n, &d); n++) {
        struct entry *e = find(d.id);
        if (e && d.flags & DISK_F_SYSTEM) booted.known = table_guid(e, booted.guid);
    }
}

int disk_inspect(uint32_t id, struct disk_scan *s, struct gpt_table *t)
{
    struct entry *e = present(id);
    if (!e) return -19;
    void *buf = kmalloc_owner(GPT_SECTOR_MAX, OWNER_KERNEL);
    if (!buf) return -12;
    struct gpt_io io = io_of(e);
    disk_scan(&io, s, t, buf);
    kfree(buf);
    return 0;
}

/* What an erase of the disk would destroy (lib/diskguard.c). s: disk_scan() of the same disk. */
static enum erase_lock erase_found(const struct entry *e, const struct disk_scan *s)
{
    void *buf = kmalloc_owner(GUARD_BUF, OWNER_KERNEL);
    if (!buf) return ERASE_UNREADABLE;
    struct gpt_io io = io_of(e);
    enum erase_lock r = guard_erase_check(&io, s, buf);
    kfree(buf);
    return r;
}

static uint8_t lock_of(const struct entry *e)
{
    const struct disk *d = &e->d;
    if (d->flags & (DISK_F_SYSTEM | DISK_F_LOG)) return C3_LOCK_SYSTEM;
    if (!(d->flags & DISK_F_REMOVABLE) && !internal_erase_open()) return C3_LOCK_INTERNAL;
    uint8_t identity = identity_lock(e);
    if (identity) return identity;
    if (d->flags & DISK_F_LOCKED) return C3_LOCK_UNREADABLE;
    if (!d->write || d->flags & DISK_F_READONLY || d->sector_size != 512) return C3_LOCK_READONLY;
    if (!guard_write_machine(d->flags & DISK_F_REMOVABLE, platform_is_virtual())) return C3_LOCK_MACHINE;
    return C3_LOCK_NONE;                                /* whatever it holds: that is what it is warned of */
}

static uint8_t warning_of(enum erase_lock found)
{
    switch (found) {
    case ERASE_ALLOWED:    return C3_WARN_NONE;
    case ERASE_OS:         return C3_WARN_SYSTEM;
    case ERASE_UNREADABLE: return C3_WARN_UNREADABLE;
    default:               return C3_WARN_UNKNOWN;
    }
}

void disk_erase_verdict(uint32_t id, const struct disk_scan *s, uint8_t *lock, uint8_t *warning)
{
    struct entry *e = present(id);
    if (!e) {
        *lock = C3_LOCK_UNREADABLE;
        *warning = C3_WARN_UNREADABLE;
        return;
    }
    *lock = lock_of(e);
    *warning = warning_of(erase_found(e, s));
}

/* ---- the one job that writes (docs/system/disks-design.md 6.2) ---- */

static struct {
    bool running, ran;
    struct entry *e;
    uint32_t id;
    int task, asker;
    uint32_t task_serial, asker_serial;
    struct disk_range range[DISK_RANGES_MAX];
    unsigned nranges;
    disk_job_fn fn;
    void *arg;
    enum disk_purpose purpose;
    struct disk_seen seen;                  /* the disk as it was asked about */
    struct disk_seen_work work;
    bool wrote;
    int result;
    struct blockdev view;
} job;
static struct rmutex job_lock = RMUTEX_INIT;    /* guards the start of a job and the opening of volumes */

static struct disk_identity identity_of(const struct disk *d)
{
    struct disk_identity id;
    memset(&id, 0, sizeof(id));
    memcpy(id.model, d->model, sizeof(id.model));
    memcpy(id.serial, d->serial, sizeof(id.serial));
    memcpy(id.eui64, d->eui64, sizeof(id.eui64));
    memcpy(id.nguid, d->nguid, sizeof(id.nguid));
    id.nsid = d->nsid;
    id.sector_size = d->sector_size;
    id.sectors = d->sectors;
    return id;
}

/* The drive is asked, where its driver can; one that does not answer as before has left the list */
static int probe_identify(void *ctx, struct disk_identity *now)
{
    struct entry *e = ctx;
    rmutex_lock(&e->io);
    int r = e->gone ? BLK_ENODEV : 0;
    if (!r && e->d.identify) r = e->d.identify(e->d.ctx, now);
    else if (!r) *now = identity_of(&e->d);
    rmutex_unlock(&e->io);
    struct disk_identity registered = identity_of(&e->d);
    if (r || !disk_identity_same(&registered, now)) disk_remove(e->id);
    return r;
}

static struct disk_probe probe_of(struct entry *e) { return (struct disk_probe){ probe_identify, e }; }

/* Can the person tell this disk from every other one? No two listed disks may have the same identity, and one
 * without a serial number may not share its model and size with another. */
static bool told_apart(const struct entry *e)
{
    const struct disk *d = &e->d;
    bool ok = true;
    rmutex_lock(&table);
    for (unsigned i = 0; i < DISKS_MAX && ok; i++) {
        const struct entry *o = table_[i];
        if (!o || o == e || o->gone) continue;
        struct disk_identity a = identity_of(&o->d), b = identity_of(d);
        ok = !disk_identity_same(&a, &b) && (d->serial[0] || strcmp(o->d.model, d->model) || o->d.sectors != d->sectors);
    }
    rmutex_unlock(&table);
    return ok;
}

/* Why the disk cannot be written for this purpose: what it holds is never a reason, nor, to install onto, that it
 * is external: whoever installs chooses, and is warned of what is on the disk */
static uint32_t refusal_of(const struct entry *e, enum disk_purpose purpose)
{
    const struct disk *d = &e->d;
    bool removable = d->flags & DISK_F_REMOVABLE;
    uint32_t no = 0;
    if (!d->write || d->flags & (DISK_F_READONLY | DISK_F_LOCKED)) no |= DISK_NO_DEVICE_WRITE;
    if (d->flags & (DISK_F_SYSTEM | DISK_F_LOG) || (job.running && job.e == e) || identity_lock(e)) no |= DISK_NO_IN_USE;
    if (e->volumes) no |= DISK_NO_MOUNTED;
    if (d->sector_size != 512) no |= DISK_NO_SECTOR_SIZE;
    else if (purpose == DISK_INSTALL && d->sectors < install_min_sectors()) no |= DISK_NO_TOO_SMALL;
    if (purpose != DISK_INSTALL && !guard_write_machine(removable, platform_is_virtual())) no |= DISK_NO_MACHINE;
    if (!removable && !(purpose == DISK_ERASE ? internal_erase_open() : INTERNAL_GRANT)) no |= DISK_NO_INTERNAL;
    if (!told_apart(e)) no |= DISK_NO_IDENTITY;
    return no;
}

uint32_t disk_refusal(uint32_t id, enum disk_purpose purpose)
{
    struct entry *e = present(id);
    return e ? refusal_of(e, purpose) : DISK_NO_DEVICE_WRITE;
}

int disk_consent_target(uint32_t id, char out[DISK_TARGET_MAX])
{
    struct entry *e = present(id);
    if (!e) return -19;
    ksnprintf(out, DISK_TARGET_MAX, "d%u.%u", (unsigned)e->id, (unsigned)e->change);
    return 0;
}

/* Still not the system's, and nothing of it mounted? */
static bool still_free(const struct entry *e)
{
    return !e->gone && !(e->d.flags & (DISK_F_SYSTEM | DISK_F_LOG)) && !e->volumes && !identity_lock(e);
}

static bool alive(void) { return !job.e->gone && task_alive(job.asker, job.asker_serial); }

static int job_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    if (!job.running || current_task->id != job.task || current_task->serial != job.task_serial || !alive())
        return BLK_EROFS;
    if (count > dev->max_count) return BLK_EINVAL;
    bool declared = false;
    for (unsigned i = 0; i < job.nranges && !declared; i++)
        declared = sector >= job.range[i].first && inside(job.range[i].count, sector - job.range[i].first, count);
    if (!declared) return BLK_EROFS;
    struct entry *e = job.e;
    struct gpt_io io = io_of(e);
    struct disk_probe probe = probe_of(e);
    if (!job.seen.written && !still_free(e)) job.seen.lost = true;
    if (!disk_seen_write(&job.seen, &probe, &io, &job.work)) return BLK_EROFS;
    job.wrote = true;
    rmutex_lock(&e->io);
    int r = e->gone ? BLK_ENODEV : e->d.write(e->d.ctx, sector, buf, count);
    rmutex_unlock(&e->io);
    return r;
}

static int job_sync(const struct blockdev *dev)
{
    (void)dev;
    struct entry *e = job.e;
    rmutex_lock(&e->io);
    int r = e->gone ? BLK_ENODEV : e->d.sync ? e->d.sync(e->d.ctx) : 0;
    rmutex_unlock(&e->io);
    return r;
}

static bool in_job(void)
{
    return job.running && current_task->id == job.task && current_task->serial == job.task_serial;
}

int disk_job_table_written(void)
{
    if (!in_job()) return -116;
    struct gpt_io io = io_of(job.e);
    return disk_seen_table_written(&job.seen, &io, &job.work) ? 0 : -116;
}

int disk_job_phase(void)
{
    if (!in_job()) return -116;
    struct gpt_io io = io_of(job.e);
    struct disk_probe probe = probe_of(job.e);
    return disk_seen_phase(&job.seen, &probe, &io, &job.work) ? 0 : -116;
}

static void job_task(void *arg)
{
    (void)arg;
    job.task = current_task->id;
    job.task_serial = current_task->serial;
    int result = job.fn(&job.view, job.arg);
    job_sync(&job.view);
    job.e->change++;
    job.result = job.seen.lost ? -116 : result;
    job.running = false;                /* from here on the view refuses every write */
}

/* ---- the question on the screen: only the keyboard of this machine can answer it ---- */
#define ASK_LINES       8
#define ASK_WIDTH       64
#define TAIL            4               /* characters of the serial that are typed */
/* The administrator's dialog asks for the end of the serial besides the password; false: the password alone */
#define TYPE_SERIAL     true

static const char *const bus_name[] = { "virtio", "USB", "NVMe", "SATA" };

/* What is typed to say which disk is meant: the last four characters of the serial, more when another listed
 * disk ends the same way; "none" for a disk without a serial number */
static const char *serial_tail(uint32_t id, const char *serial)
{
    size_t len = strlen(serial), n = len < TAIL ? len : TAIL;
    if (!len) return "none";
    rmutex_lock(&table);
    for (unsigned i = 0; i < DISKS_MAX; i++) {
        const struct entry *o = table_[i];
        if (!o || o->gone || o->id == id) continue;
        size_t other = strlen(o->d.serial);
        while (n < len && n < DISK_TAIL_MAX - 1 && n <= other && !memcmp(serial + len - n, o->d.serial + other - n, n)) n++;
    }
    rmutex_unlock(&table);
    return serial + len - n;
}

int disk_report_of(uint32_t id, struct disk_report *out)
{
    struct report_disk *disks = kmalloc_owner(DISKS_MAX * sizeof(*disks), OWNER_KERNEL);
    struct report_work *w = kmalloc_owner(sizeof(*w), OWNER_KERNEL);
    char (*names)[DISK_MODEL_MAX + DISK_TAIL_MAX] = kmalloc_owner(DISKS_MAX * sizeof(*names), OWNER_KERNEL);
    int r = disks && w && names ? -19 : -12;
    if (r == -19) {
        unsigned n = 0, at = DISKS_MAX;
        bool locked = false;
        struct entry *entries[DISKS_MAX];
        rmutex_lock(&table);
        for (unsigned i = 0; i < DISKS_MAX; i++) {
            struct entry *e = table_[i];
            if (!e || e->gone || (e->d.flags & (DISK_F_SYSTEM | DISK_F_LOG) && e->id != id)) continue;
            if (e->id == id) at = n;
            entries[n++] = e;
        }
        rmutex_unlock(&table);                  /* entries stay where they are until the next boot */
        for (unsigned i = 0; i < n; i++) {
            const struct entry *e = entries[i];
            char model[DISK_MODEL_MAX];
            strlcpy(model, e->d.model[0] ? e->d.model : "a disk", sizeof(model));
            ksnprintf(names[i], sizeof(names[i]), "%s %s", model,
                      e->d.serial[0] ? serial_tail(e->id, e->d.serial) : "");
            disks[i] = (struct report_disk){ .io = io_of(e), .name = names[i] };
            if (i == at) locked = e->d.flags & DISK_F_LOCKED;
        }
        if (at < DISKS_MAX) {
            disk_report(disks, n, at, locked, w, out);
            r = 0;
        }
    }
    kfree(names);
    kfree(w);
    kfree(disks);
    return r;
}

/* "Samsung SSD 1234": a disk as the person knows it; 'most' bytes of the model at most */
static void disk_name(char *out, size_t max, const struct entry *e, size_t most)
{
    char model[DISK_MODEL_MAX];
    strlcpy(model, e->d.model[0] ? e->d.model : "disk", most < sizeof(model) ? most : sizeof(model));
    ksnprintf(out, max, "%s%s%s", model, e->d.serial[0] ? " " : "",
              e->d.serial[0] ? serial_tail(e->id, e->d.serial) : "");
}

/* Ask at the machine: what is erased, the worst that follows and that it cannot be undone. abandoned: the question
 * is taken back. false: not confirmed, which includes no answer in time. */
static bool ask(const struct entry *e, enum disk_purpose purpose, bool keep, bool (*abandoned)(void *arg), void *arg)
{
    struct disk_report *report = kmalloc_owner(sizeof(*report), OWNER_KERNEL);
    char (*text)[ASK_WIDTH] = kmalloc_owner(ASK_LINES * ASK_WIDTH, OWNER_KERNEL);
    bool yes = false;
    if (text && report && !disk_report_of(e->id, report)) {
        const char *lines[ASK_LINES];
        unsigned n = 0;
        char title[64], named[48];
        disk_name(named, sizeof(named), e, 25);
        if (keep) {
            ksnprintf(title, sizeof(title), "Reinstall MeoOS on %s?", named);
            strlcpy(text[n++], "Your files are kept.", ASK_WIDTH);
            strlcpy(text[n++], "The system and its start files are replaced.", ASK_WIDTH);
        }
        else if (purpose == DISK_INSTALL) ksnprintf(title, sizeof(title), "Erase %s and install MeoOS?", named);
        else {                              /* this title does not name the disk: the lines do */
            char size[16];
            strlcpy(title, e->d.flags & DISK_F_REMOVABLE ? "Erase this disk?" : "Erase this internal disk?", sizeof(title));
            ksnprintf(text[n++], ASK_WIDTH, "%s, %s, %s", named,
                      report_size(e->d.sectors * e->d.sector_size, size), bus_name[e->d.bus]);
        }
        for (unsigned i = 0; !keep && i < 2 && report->warn[i][0]; i++) strlcpy(text[n++], report->warn[i], ASK_WIDTH);
        ksnprintf(text[n++], ASK_WIDTH, "This cannot be undone.");
        for (unsigned i = 0; i < n; i++) lines[i] = text[i];
        yes = confirm_ask(title, lines, (int)n, 60000, abandoned, arg) == CONFIRM_ACCEPT;
    }
    kfree(report);
    kfree(text);
    return yes;
}

/* The question is taken back when the disk leaves */
static bool disk_left(void *arg) { return ((const struct entry *)arg)->gone; }

static int start(uint32_t id, uint32_t change, enum disk_purpose purpose, const struct disk_range *ranges,
                 unsigned nranges, disk_job_fn fn, void *arg)
{
    if (job.running) return -16;
    struct entry *e = present(id);
    if (!e) return -19;
    if (e->change != change) return -116;
    if (!nranges || nranges > DISK_RANGES_MAX) return -22;
    for (unsigned i = 0; i < nranges; i++)
        if (!inside(e->d.sectors, ranges[i].first, ranges[i].count)) return -22;
    char target[DISK_TARGET_MAX];
    /* an installation that is not granted the whole disk keeps the files: the question and the consent say so */
    bool keep = purpose == DISK_INSTALL && !(nranges == 1 && !ranges[0].first && ranges[0].count == e->d.sectors);
    ksnprintf(target, sizeof(target), "d%u.%u%s", (unsigned)e->id, (unsigned)e->change, keep ? "k" : "");
    bool internal_erase = purpose == DISK_ERASE && !(e->d.flags & DISK_F_REMOVABLE);
    const char *action = purpose == DISK_INSTALL ? "disk-install" : internal_erase ? "disk-erase-internal" : "disk-erase";
    if (!session_admin_use(action, target)) return -13;
    if (refusal_of(e, purpose)) return -1;
    struct disk_seen *seen = kmalloc_owner(sizeof(*seen), OWNER_KERNEL);
    struct disk_seen_work *work = kmalloc_owner(sizeof(*work), OWNER_KERNEL);
    struct disk_identity registered = identity_of(&e->d);
    struct disk_probe probe = probe_of(e);
    struct gpt_io io = io_of(e);
    bool taken = seen && work && disk_seen_take(seen, &registered, &probe, &io, work);
    kfree(work);
    if (!taken) {
        kfree(seen);
        return -116;
    }
    job.seen = *seen;                   /* no job runs, and job_lock is held */
    kfree(seen);
    /* Every erase and installation is also confirmed at the machine */
    if (!ask(e, purpose, keep, disk_left, e)) return -13;
    if (e->change != change || e->gone) return -116;
    if (refusal_of(e, purpose)) return -1;

    job.e = e;
    job.id = id;
    job.asker = current_task->id;
    job.asker_serial = current_task->serial;
    memcpy(job.range, ranges, nranges * sizeof(*ranges));
    job.nranges = nranges;
    job.fn = fn;
    job.arg = arg;
    job.purpose = purpose;
    job.wrote = false;
    job.view = e->view;
    job.view.write = job_write;
    job.view.sync = job_sync;
    job.view.flags &= ~BLK_READONLY;
    job.task = -1;
    job.running = job.ran = true;
    if (task_create("disk-job", job_task, NULL, 16384, 1, current_task->tty) < 0) {
        job.running = job.ran = false;
        return -12;
    }
    return 0;
}

int disk_job_start(uint32_t id, uint32_t change, enum disk_purpose purpose, const struct disk_range *ranges,
                   unsigned nranges, disk_job_fn fn, void *arg)
{
    rmutex_lock(&job_lock);
    int r = start(id, change, purpose, ranges, nranges, fn, arg);
    rmutex_unlock(&job_lock);
    return r;
}

int disk_job_state(uint32_t *id, int *result, enum disk_purpose *what, bool *wrote)
{
    if (!job.ran) return -2;
    if (id) *id = job.id;
    if (what) *what = job.purpose;
    if (wrote) *wrote = job.wrote;
    if (job.running) return 1;
    if (result) *result = job.result;
    return 0;
}

bool disk_grant_held(void) { return job.running; }

/* ---- the dialog's words ---- */
static bool number(const char **at, uint32_t *out)
{
    const char *p = *at;
    uint32_t n = 0;
    for (; *p >= '0' && *p <= '9' && p - *at < 9; p++) n = n * 10 + (uint32_t)(*p - '0');
    if (p == *at) return false;
    *at = p;
    *out = n;
    return true;
}

bool disk_consent_words(const char *action, const char *target, char question[64], char detail[2][52],
                        char tail[DISK_TAIL_MAX])
{
    bool erase = !strcmp(action, "disk-erase"), internal = !strcmp(action, "disk-erase-internal");
    uint32_t id, change;
    if (!erase && !internal && strcmp(action, "disk-install")) return false;
    if (*target++ != 'd' || !number(&target, &id) || *target++ != '.' || !number(&target, &change))
        return false;
    bool keep = !erase && !internal && *target == 'k';   /* a reinstallation that keeps the files */
    if (keep) target++;
    if (*target) return false;
    struct entry *e = present(id);
    if (!e || e->change != change) return false;
    /* an internal disk has its own action: the consent for an external one does not serve */
    if ((erase && !(e->d.flags & DISK_F_REMOVABLE)) || (internal && e->d.flags & DISK_F_REMOVABLE)) return false;
    strlcpy(tail, TYPE_SERIAL ? serial_tail(id, e->d.serial) : "", DISK_TAIL_MAX);
    if (!erase && !internal) {                      /* an installation: the question names the disk, as its page does */
        char named[64];
        disk_name(named, sizeof(named), e, 38 - strlen(serial_tail(id, e->d.serial)));    /* what 'question' holds */
        ksnprintf(question, 64, keep ? "Reinstall MeoOS on %s?" : "Erase %s and install MeoOS?", named);
        detail[0][0] = detail[1][0] = 0;
        return true;
    }
    strlcpy(question, erase ? "Erase this disk?" : "Erase this internal disk?", 64);
    char model[33];                     /* ksnprintf has no precision: cut to leave room for the size */
    strlcpy(model, e->d.model[0] ? e->d.model : "Disk", sizeof(model));
    char size[16];
    ksnprintf(detail[0], 52, "%s, %s", model, report_size(e->d.sectors * e->d.sector_size, size));
    strlcpy(detail[1], "Everything on it will be lost.", 52);
    return true;
}

/* ---- mounted volumes ---- */
static int volume_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    const struct disk_volume *v = dev->ctx;
    struct entry *e = v->entry;
    if (!inside(dev->sectors, sector, count) || count > dev->max_count) return BLK_EINVAL;
    return e->view.read(&e->view, v->first + sector, buf, count);
}

static int volume_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    const struct disk_volume *v = dev->ctx;
    struct entry *e = v->entry;
    if (dev->flags & BLK_READONLY) return BLK_EROFS;
    if (!inside(dev->sectors, sector, count) || count > dev->max_count) return BLK_EINVAL;
    rmutex_lock(&e->io);
    int r = e->gone ? BLK_ENODEV : e->d.write(e->d.ctx, v->first + sector, buf, count);
    rmutex_unlock(&e->io);
    return r;
}

static int volume_sync(const struct blockdev *dev)
{
    const struct disk_volume *v = dev->ctx;
    struct entry *e = v->entry;
    if (dev->flags & BLK_READONLY) return 0;
    rmutex_lock(&e->io);
    int r = e->gone ? BLK_ENODEV : e->d.sync ? e->d.sync(e->d.ctx) : 0;
    rmutex_unlock(&e->io);
    return r;
}

int disk_volume_open(uint32_t id, uint64_t first, uint64_t count, struct disk_volume *out)
{
    int r = 0;
    rmutex_lock(&job_lock);
    struct entry *e = present(id);
    if (!e) r = -19;
    else if (e->d.flags & (DISK_F_SYSTEM | DISK_F_LOG)) r = -1;
    else if (job.running && job.e == e) r = -16;
    else if (!inside(e->d.sectors, first, count)) r = -22;
    else {
        bool write = e->d.flags & DISK_F_REMOVABLE && !(e->d.flags & DISK_F_READONLY) && e->d.write &&
                     platform_is_virtual();
        *out = (struct disk_volume){ .entry = e, .first = first, .dev = e->view };
        out->dev.read = volume_read;
        out->dev.write = volume_write;
        out->dev.sync = volume_sync;
        out->dev.release = NULL;
        out->dev.sectors = count;
        out->dev.ctx = out;
        if (write) out->dev.flags &= ~BLK_READONLY;
        e->volumes++;
    }
    rmutex_unlock(&job_lock);
    return r;
}

void disk_volume_close(struct disk_volume *v)
{
    struct entry *e = v->entry;
    rmutex_lock(&job_lock);
    if (e) e->volumes--;
    v->entry = NULL;
    rmutex_unlock(&job_lock);
}

bool disk_volume_gone(const struct disk_volume *v) { return ((const struct entry *)v->entry)->gone; }

void disk_set_ejected(uint32_t id, bool ejected)
{
    rmutex_lock(&job_lock);
    struct entry *e = present(id);
    bool now = e && ejected && e->d.flags & DISK_F_REMOVABLE && !e->volumes;
    bool changed = e && now != e->ejected;
    if (changed) e->ejected = now;
    rmutex_unlock(&job_lock);
    if (changed) vfs_disk_event(id, !now);
}

/* ---- the system of an installed disk ---- */
static struct {
    struct entry *e;
    uint64_t first;
    struct blockdev dev;
    uint8_t guid[16];
    unsigned nown;
    struct { uint64_t first, end; } own[DISK_ROOT_RANGES];     /* the boot-state and slot partitions */
} rootd;

/* include/installwrite.h: install_type_state and install_type_slot */
static bool is_system_part(const uint8_t type[16])
{
    return !memcmp(type, install_type_state, 16) || !memcmp(type, install_type_slot, 16);
}

static int root_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    if (count > dev->max_count || !inside(dev->sectors, sector, count)) return BLK_EINVAL;
    rmutex_lock(&rootd.e->io);
    int r = rootd.e->d.read(rootd.e->d.ctx, rootd.first + sector, buf, count);
    rmutex_unlock(&rootd.e->io);
    return r;
}

static int root_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    if (dev->flags & BLK_READONLY) return BLK_EROFS;
    if (count > dev->max_count || !inside(dev->sectors, sector, count)) return BLK_EINVAL;
    rmutex_lock(&rootd.e->io);
    int r = rootd.e->d.write(rootd.e->d.ctx, rootd.first + sector, buf, count);
    rmutex_unlock(&rootd.e->io);
    return r;
}

static int root_sync(const struct blockdev *dev)
{
    if (dev->flags & BLK_READONLY) return 0;
    rmutex_lock(&rootd.e->io);
    int r = rootd.e->d.sync ? rootd.e->d.sync(rootd.e->d.ctx) : 0;
    rmutex_unlock(&rootd.e->io);
    return r;
}

bool disk_root_data(uint64_t *addr, uint64_t *len)
{
    if (!rootd.e) return false;
    *addr = rootd.first * 512;
    *len = rootd.dev.sectors * 512;
    return true;
}

bool system_live(void)
{
#ifdef DISK_INTERNAL_GRANT
    uint64_t addr, len;
    return !disk_root_data(&addr, &len);
#else
    return false;
#endif
}

uint64_t disk_root_sectors(void) { return rootd.e ? rootd.e->d.sectors : 0; }

int disk_root_read(uint64_t addr, void *buf, uint32_t len)
{
    static uint8_t sector[512];                 /* a piece of a sector; guarded by the disk's lock */
    uint8_t *to = buf;
    if (!rootd.e) return BLK_ENODEV;
    uint64_t size = rootd.e->d.sectors * 512;
    if (addr > size || len > size - addr) return BLK_EINVAL;
    int r = 0;
    rmutex_lock(&rootd.e->io);
    while (len && !r) {
        uint32_t skip = (uint32_t)(addr % 512), n;
        if (skip || len < 512) {
            n = len < 512 - skip ? len : 512 - skip;
            r = rootd.e->d.read(rootd.e->d.ctx, addr / 512, sector, 1);
            if (!r) memcpy(to, sector + skip, n);
        } else {
            uint32_t count = len / 512 < rootd.dev.max_count ? len / 512 : rootd.dev.max_count;
            n = count * 512;
            r = rootd.e->d.read(rootd.e->d.ctx, addr / 512, to, count);
        }
        to += n;
        addr += n;
        len -= n;
    }
    rmutex_unlock(&rootd.e->io);
    return r;
}

static struct { uint64_t first, end; } root_ranges[DISK_ROOT_RANGES];       /* sectors; set once, at boot */

void disk_root_allow(uint64_t addr, uint64_t len)
{
    if (!rootd.e || addr % 512 || len % 512 || !len) return;
    uint64_t first = addr / 512, end = first + len / 512;
    unsigned k = 0;                             /* the start of a boot-state or slot partition, not longer than it */
    while (k < rootd.nown && !(rootd.own[k].first == first && end > first && end <= rootd.own[k].end)) k++;
    if (k == rootd.nown) return;
    for (unsigned i = 0; i < DISK_ROOT_RANGES; i++)
        if (!root_ranges[i].end) {
            root_ranges[i].first = first;
            root_ranges[i].end = end;
            return;
        }
}

int disk_root_sys_write(uint64_t addr, const void *buf, uint32_t len)
{
    if (!rootd.e) return BLK_ENODEV;
    if (rootd.dev.flags & BLK_READONLY) return BLK_EROFS;
    if (addr % 512 || len % 512 || !len) return BLK_EINVAL;
    uint64_t first = addr / 512, count = len / 512;
    unsigned i;
    for (i = 0; i < DISK_ROOT_RANGES; i++)
        if (first >= root_ranges[i].first && first < root_ranges[i].end && count <= root_ranges[i].end - first) break;
    if (i == DISK_ROOT_RANGES) return BLK_EROFS;
    int r = 0;
    const uint8_t *from = buf;
    rmutex_lock(&rootd.e->io);
    for (uint32_t n; count && !r; count -= n, first += n, from += (size_t)n * 512) {
        n = count < rootd.dev.max_count ? (uint32_t)count : rootd.dev.max_count;
        r = rootd.e->d.write(rootd.e->d.ctx, first, from, n);
    }
    rmutex_unlock(&rootd.e->io);
    return r;
}

const struct blockdev *disk_root_open(const uint8_t guid[16])
{
    static const uint8_t data_type[16] = { 0x15, 0x3b, 0x44, 0x18, 0xab, 0x07, 0xae, 0x4d,
                                           0x89, 0x91, 0xee, 0x8e, 0x8c, 0x72, 0xff, 0x56 };
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    void *buf = kmalloc_owner(GPT_SECTOR_MAX, OWNER_KERNEL);
    struct entry *found = NULL;
    uint64_t first = 0, count = 0;
    unsigned twins = 0;
    for (unsigned i = 0; t && buf && !rootd.e && i < DISKS_MAX; i++) {
        struct entry *e = table_[i];                    /* at boot: nobody else uses the list yet */
        if (!e || e->gone || e->d.flags & DISK_F_REMOVABLE || e->d.sector_size != 512) continue;
        struct gpt_io io = io_of(e);
        if (gpt_read(&io, t, buf) != GPT_OK || t->flags || memcmp(t->disk_guid, guid, 16)) continue;
        twins++;
        unsigned parts = 0;
        for (unsigned p = 0; p < t->nparts; p++)
            if (!memcmp(t->part[p].type, data_type, 16)) {
                first = t->part[p].first;
                count = t->part[p].last - first + 1;
                parts++;
            }
        if (parts == 1) {
            found = e;
            rootd.nown = 0;                             /* gpt_read() has seen that no two partitions overlap */
            for (unsigned p = 0; p < t->nparts && rootd.nown < DISK_ROOT_RANGES; p++)
                if (is_system_part(t->part[p].type)) {
                    rootd.own[rootd.nown].first = t->part[p].first;
                    rootd.own[rootd.nown++].end = t->part[p].last + 1;
                }
        }
    }
    kfree(buf);
    kfree(t);
    if (twins != 1 || !found) {
        if (twins > 1) kprintf("[disks] two disks carry the identifier of the disk started from: neither is used\n");
        return NULL;
    }
    bool writable = false;
#ifdef DISK_INTERNAL_ROOT
    writable = found->d.write && !(found->d.flags & (DISK_F_READONLY | DISK_F_LOCKED));
#endif
    found->d.flags |= DISK_F_SYSTEM;
    rootd.e = found;
    rootd.first = first;
    memcpy(rootd.guid, guid, 16);
    rootd.dev = (struct blockdev){ .read = root_read, .write = root_write, .sync = root_sync, .sector_size = 512,
                                   .max_count = found->view.max_count, .sectors = count,
                                   .flags = BLK_KEEP_BLANK | (writable ? BLK_WRITE_CACHE : BLK_READONLY) };
    return &rootd.dev;
}

bool disk_root_unchanged(void)
{
    if (!rootd.e || rootd.e->gone) return false;
    struct gpt_table *t = kmalloc_owner(sizeof(*t), OWNER_KERNEL);
    void *buf = kmalloc_owner(GPT_SECTOR_MAX, OWNER_KERNEL);
    bool same = false;
    if (t && buf) {
        struct gpt_io io = io_of(rootd.e);
        if (gpt_read(&io, t, buf) == GPT_OK && !t->flags && !memcmp(t->disk_guid, rootd.guid, 16)) {
            unsigned own = 0, data = 0;
            for (unsigned p = 0; p < t->nparts; p++) {
                data += t->part[p].first == rootd.first && t->part[p].last + 1 == rootd.first + rootd.dev.sectors;
                for (unsigned k = 0; k < rootd.nown; k++)
                    own += is_system_part(t->part[p].type) && t->part[p].first == rootd.own[k].first &&
                           t->part[p].last + 1 == rootd.own[k].end;
            }
            same = data == 1 && own == rootd.nown;
        }
    }
    kfree(buf);
    kfree(t);
    return same;
}

/* ---- partition views ---- */
static int part_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    const struct disk_part *p = dev->ctx;
    if (!inside(dev->sectors, sector, count)) return BLK_EINVAL;
    return p->parent->read(p->parent, p->first + sector, buf, count);
}

static int part_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    const struct disk_part *p = dev->ctx;
    if (!inside(dev->sectors, sector, count)) return BLK_EINVAL;
    return p->parent->write(p->parent, p->first + sector, buf, count);      /* the parent decides */
}

static int part_sync(const struct blockdev *dev)
{
    const struct disk_part *p = dev->ctx;
    return p->parent->sync(p->parent);
}

int disk_part_view(const struct blockdev *parent, uint64_t first, uint64_t count, struct disk_part *out)
{
    if (!inside(parent->sectors, first, count)) return BLK_EINVAL;
    *out = (struct disk_part){ .parent = parent, .first = first, .dev = *parent };
    out->dev.read = part_read;
    out->dev.write = part_write;
    out->dev.sync = part_sync;
    out->dev.release = NULL;
    out->dev.sectors = count;
    out->dev.ctx = out;
    return 0;
}
