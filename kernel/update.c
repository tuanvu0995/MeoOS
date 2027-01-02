/* Immutable system with A/B slots: kernel side. Architecture independent; everything it needs
 * from the platform is in struct update_port (include/update.h). See docs/system/updates.md and ab.h.
 *
 *   - at boot: finds the A/B superblock, hands the filesystem only the data partition, locks the
 *     running slot read-only in the block driver, reads what the stage loader decided
 *   - "update apply": verifies a signed image from the data partition, writes it to the inactive
 *     slot, verifies what was written, and only then marks the slot pending
 *   - a pending slot that booted is confirmed once the system is healthy; if that does not happen
 *     in time the system restarts and the loader's try counter takes it back to the last good slot
 *
 * A disk without the superblock is used as before (one littlefs over the whole disk, no updates). */
#include "c3os.h"
#include "ab.h"
#include "sha256.h"
#include "update.h"
#include "reliab.h"
#include "session.h"
#include "users.h"
#include "pathbuf.h"
#include "proc.h"                   /* sysimg_damaged() */

#define port update_port
/* a version number as text; the buffer lives to the end of the enclosing block */
#define VTEXT(v) ab_version_text((v), (char[AB_VERSION_TEXT]){ 0 })

#ifndef C3OS_SYSVER
#define C3OS_SYSVER 0               /* c3version.h: make's VERSION as a number */
#endif
#define CHUNK            0x10000u
#define NO_FLUSH_NOTE "this disk cannot flush its write cache: an update that is being installed may be lost on a power cut (the installed system stays bootable)"
#define WHY_SHUTDOWN "interrupted by shutdown"
#define WHY_CUT      "interrupted by a restart or power loss"
#define HEALTH_STABLE_MS 3000       /* the system must look healthy for this long before a trial slot is confirmed */
#ifndef UPDATE_CONFIRM_TIMEOUT_MS
#define UPDATE_CONFIRM_TIMEOUT_MS 90000     /* a trial slot that is not healthy by then is restarted */
#endif

static struct ab_io io;
static const struct blockdev *disk;
static struct blockdev data_dev;
static bool partitioned;           /* slots and boot state are partitions (port.layout): "disk" is the data one */
static bool refused_disk;           /* the disk has a superblock of ours that cannot be used: no root device */
static struct ab_super sb;
static struct ab_handoff boot;      /* copy of what the loader left; magic 0 = started without the loader */
static bool ab_disk;
static bool trial_open;             /* running a pending slot that is not confirmed yet */
static struct rmutex lock;          /* boot state and slots; an installation holds it from start to end */

/* ---- what user interfaces read: progress of the running (or last) "apply" and a snapshot of the
 * update state. Both are behind view_lock, which is only ever held for a copy, so that a reader
 * never waits for an installation (which holds "lock" for minutes). Order: lock, then view_lock. ---- */
static struct rmutex view_lock;
static struct update_progress prog;
static struct update_info view;     /* refreshed by view_refresh() at every change; supported = 0 until the first one */
static volatile bool applying;
static bool apply_console;          /* apply() was called by the shell command: also print */
static bool console_mid_line;       /* it printed a percent that the next line goes over */
static bool apply_opened;           /* the file was opened: from here on a failure is worth recording */
static bool apply_writing;          /* the image was accepted: a failure now is an installation failure */
static bool apply_slot_changed;     /* the boot state says "writing": whatever the slot held before is gone */
static uint32_t apply_version;      /* version of the image being applied, once its header was read */
static char apply_path[VPATH_MAX];
/* For an installation that a process asked for: the header an administrator approved, all zero if the
 * file had no valid header to approve. The installation takes no other. */
static uint8_t approved_hdr[AB_IMG_HDR];
static bool apply_needs_approval;

/* "applying" belongs to whoever sets it. Atomic, not under "lock": a running installation holds that. */
static bool claim_apply(void) { return !__atomic_exchange_n(&applying, true, __ATOMIC_SEQ_CST); }

/* Why a write or sync of the disk failed, as text for the user: the one place where an error of the
 * block layer becomes a reason. A refusal because of the shutdown is not a disk fault. */
static const char *io_why(int err, const char *otherwise)
{
    return err == BLK_ESHUTDOWN || system_shutting_down() ? WHY_SHUTDOWN : otherwise;
}

static void say(int state, int percent, const char *text)
{
    rmutex_lock(&view_lock);
    prog.percent = (uint8_t)percent;
    strlcpy(prog.text, text, sizeof(prog.text));
    prog.state = (uint8_t)state;
    rmutex_unlock(&view_lock);
    if (!apply_console) return;
    /* how far the writing is, on one line that each step overwrites */
    if (state == UPDATE_WRITING) printf("\rupdate: %s", text);
    else printf("%supdate: %s\n", console_mid_line ? "\n" : "", text);
    console_mid_line = state == UPDATE_WRITING;
}

/* ---- the result of the last update, kept on the data partition so that it survives restarts ----
 * A small text file; "attempt" is the version that was installed and has not been confirmed or
 * rolled back yet, so that a later rollback can be reported with its version. */
#define LAST_FILE "/var/update.last"
static struct {
    uint32_t result, version, from, attempt, attempt_from;
    char reason[80];
    bool loaded;
} last;

static uint32_t last_field(const char *text, const char *key)
{
    const char *p = strstr(text, key);
    return p ? (uint32_t)atoi(p + strlen(key)) : 0;
}

/* 0, or -1 if the record did not reach the disk */
static int last_save(void)
{
    char buf[256];
    int n = ksnprintf(buf, sizeof(buf), "result=%u\nversion=%u\nfrom=%u\nattempt=%u\nattempt_from=%u\nreason=%s\n",
                      (unsigned)last.result, (unsigned)last.version, (unsigned)last.from, (unsigned)last.attempt,
                      (unsigned)last.attempt_from, last.reason);
    /* Replace in one step, and only with a file whose contents are already on stable storage: write
     * the new file, fsync it, then rename it over the old one. If anything fails before the rename
     * the old record stays as it is. */
    int fd = vfs_open(LAST_FILE ".new", VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) { kprintf("[update] cannot write " LAST_FILE ".new: the last result is not recorded\n"); return -1; }
    bool ok = vfs_write(fd, buf, (uint32_t)n) == n && vfs_fsync(fd) == 0;
    if (vfs_close(fd) != 0) ok = false;
    if (!ok) {
        kprintf("[update] cannot write " LAST_FILE ".new: the last result is not recorded\n");
        vfs_remove(LAST_FILE ".new");
        return -1;
    }
    if (vfs_rename(LAST_FILE ".new", LAST_FILE) != 0 || vfs_sync() != 0) {
        kprintf("[update] cannot replace " LAST_FILE ": the last result may be the previous one after a power cut\n");
        return -1;
    }
    return 0;
}

static int last_set(uint32_t result, uint32_t version, uint32_t from, const char *reason)
{
    last.result = result; last.version = version; last.from = from;
    strlcpy(last.reason, reason ? reason : "", sizeof(last.reason));
    return last_save();
}

static char slot_char(int s) { return s == AB_SLOT_A ? 'A' : s == AB_SLOT_B ? 'B' : '-'; }
static bool from_loader(void) { return boot.magic == AB_HANDOFF_MAGIC; }

/* Load the record, once per boot, and note a rollback that the loader made since it was written.
 * A rollback is known in two ways: the loader reports it for the boot in which it happened, and an
 * installed version that is neither pending nor running any more can only have been rolled back
 * (this covers a power cut between the rollback and this note). Needs the filesystem; "lock" held. */
static void last_sync(void)
{
    char buf[256];
    struct ab_state st;
    if (last.loaded) return;
    int n = file_read(LAST_FILE, buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = 0;
    last.result = last_field(buf, "result=");
    last.version = last_field(buf, "\nversion=");
    last.from = last_field(buf, "\nfrom=");
    last.attempt = last_field(buf, "\nattempt=");
    last.attempt_from = last_field(buf, "\nattempt_from=");
    const char *r = strstr(buf, "\nreason=");
    if (r) { strlcpy(last.reason, r + 8, sizeof(last.reason)); last.reason[strcspn(last.reason, "\n")] = 0; }
    last.loaded = true;

    /* A slot still marked "writing" holds an installation that did not finish. A pending version that
     * it overwrote was never tried, so that is not a rollback. */
    bool unfinished = !ab_state_load(&io, &st, NULL) &&
                      st.slot_status[boot.slot == AB_SLOT_A ? AB_SLOT_B : AB_SLOT_A] == AB_SLOT_WRITING;
    if (unfinished) kprintf("[update] the last installation did not finish; the inactive slot is not bootable\n");

    int why = boot.result == AB_RES_ROLLBACK_NO_CONFIRM || boot.result == AB_RES_ROLLBACK_VERIFY ? boot.result : AB_RES_OK;
    if (!why && !unfinished && last.attempt && !boot.trial && last.attempt != boot.version &&
        !ab_state_load(&io, &st, NULL) && st.pending == AB_NONE)
        why = AB_RES_ROLLBACK_NO_CONFIRM;
    if (why) {
        uint32_t v = last.attempt;
        last.attempt = last.attempt_from = 0;
        last_set(UPDATE_LAST_ROLLED_BACK, v, boot.version, ab_result_name(why));
        return;
    }
    /* An installation that was cut off (restart, power loss, shutdown): nothing could record its end.
     * apply() writes "interrupted" into the record before it touches the slot, so normally the record
     * already says so. Two cases are put right here:
     *   - the cut fell after the commit: the new version is running on trial, so it was installed;
     *   - there is no record at all (the file was lost, or the system that was cut off did not write
     *     one yet), but the other slot is still marked "writing". */
    if (boot.trial && last.result == UPDATE_LAST_FAILED && last.version == boot.version) {
        last.attempt = boot.version;
        last.attempt_from = last.from;
        last_set(UPDATE_LAST_INSTALLED, boot.version, last.from, "");
    } else if (last.result == UPDATE_LAST_NONE && unfinished) {
        last_set(UPDATE_LAST_FAILED, 0, boot.version, WHY_CUT);
    }
}

static int last_text(char *buf, int max)
{
    switch (last.result) {
    case UPDATE_LAST_INSTALLED:
        return ksnprintf(buf, max, "Version %s is installed and starts at the next restart.", VTEXT(last.version));
    case UPDATE_LAST_CONFIRMED:
        if (last.from) return ksnprintf(buf, max, "Updated from version %s to version %s.", VTEXT(last.from), VTEXT(last.version));
        return ksnprintf(buf, max, "Updated to version %s.", VTEXT(last.version));
    case UPDATE_LAST_ROLLED_BACK:
        if (last.version) return ksnprintf(buf, max, "The update to version %s failed to start; the system returned to version %s.",
                                           VTEXT(last.version), VTEXT(last.from));
        return ksnprintf(buf, max, "The last update failed to start; the system returned to version %s.", VTEXT(last.from));
    case UPDATE_LAST_REJECTED:
        if (last.version) return ksnprintf(buf, max, "An update to version %s was refused: %s.", VTEXT(last.version), last.reason);
        return ksnprintf(buf, max, "An update file was refused: %s.", last.reason);
    case UPDATE_LAST_FAILED:
        if (last.version) return ksnprintf(buf, max, "Installing version %s failed: %s.", VTEXT(last.version), last.reason);
        return ksnprintf(buf, max, "The last installation failed: %s.", last.reason);
    }
    return ksnprintf(buf, max, "No update has been installed yet.");
}

/* ---- the data partition as the filesystem's block device ---- */
/* Only an offset and bounds: write protection is the driver's business (the guard, ab.h) */
static bool in_data(uint64_t sector, uint32_t count) { return sector <= data_dev.sectors && count <= data_dev.sectors - sector; }
static uint64_t data_first(void) { return sb.data_off / disk->sector_size; }
static int data_read(const struct blockdev *dev, uint64_t sector, void *buf, uint32_t count)
{
    (void)dev;
    return in_data(sector, count) ? disk->read(disk, data_first() + sector, buf, count) : BLK_EINVAL;
}
static int data_write(const struct blockdev *dev, uint64_t sector, const void *buf, uint32_t count)
{
    (void)dev;
    return in_data(sector, count) ? disk->write(disk, data_first() + sector, buf, count) : BLK_EINVAL;
}
static int data_sync(const struct blockdev *dev) { (void)dev; return disk->sync(disk); }
static void data_release(const struct blockdev *dev) { (void)dev; if (disk->release) disk->release(disk); }

/* Rebuild the snapshot that update_get_info() hands out. Call with "lock" held, after every change. */
static void view_refresh(void)
{
    struct update_info v;
    struct ab_state st;
    memset(&v, 0, sizeof(v));
    v.supported = v.ab_disk = 1;
    v.test_key = ab_pubkey_is_test;
    v.slot = boot.slot;
    v.version = boot.version;
    strlcpy(v.name, boot.name, sizeof(v.name));
    v.trial = trial_open;
    v.pending = AB_NONE;
    if (!ab_state_load(&io, &st, NULL)) {
        int other = boot.slot == AB_SLOT_A ? AB_SLOT_B : AB_SLOT_A;
        v.pending = st.pending;
        v.tries = st.tries;
        v.other_status = st.slot_status[other];
        v.other_version = st.slot_version[other];
        /* its readable version stands in the image header of the slot; only shown, so the signature that was
         * checked at installation is not checked again */
        struct ab_image h;
        if (v.other_version && !io.read(sb.slot_off[other], &h, sizeof(h)) && !memcmp(h.magic, AB_IMG_MAGIC, sizeof(h.magic)) &&
            h.version == v.other_version) {
            h.name[sizeof(h.name) - 1] = 0;
            strlcpy(v.other_name, h.name, sizeof(v.other_name));
        }
    }
    last_sync();
    v.last_result = (uint8_t)last.result;
    v.last_version = last.version;
    last_text(v.last_text, sizeof(v.last_text));
    rmutex_lock(&view_lock);
    view = v;
    rmutex_unlock(&view_lock);
}

/* Healthy = the data partition is mounted, init is supervising, the console service is running, and the
 * platform agrees (display server up). A new system that cannot mount the volume the old one used must not
 * be confirmed; a blank partition is formatted at boot and then counts as mounted. None of this looks at
 * names: a task can be called anything, service names come from
 * /etc/inittab and from packages, and both are outside the signed system image. What counts:
 *   - init: the task that runs init_task(), alive and passing through its supervisor loop;
 *   - console: the task in which the built-in getty serves the system console (recorded by the
 *     getty code), and init must have started exactly that task as one of its services;
 *   - platform: see struct update_port.healthy.
 * key identifies the instances that were checked. The caller requires the same key for the whole
 * HEALTH_STABLE_MS, so a service that crashes and is restarted in a loop never counts.
 * A system program that did not match its sum (sysimg_damaged()) makes the system unhealthy until it
 * restarts; update_confirm() refuses a trial slot then too. The slot is not marked bad: the loader decides. */
static bool healthy(uint32_t key[2])
{
    int id;
    key[1] = 0;
    return !sysimg_damaged() && vfs_mounted() && init_supervising() && console_service_task(&id, &key[0]) &&
           init_started(id, key[0]) && (!port.healthy || port.healthy(&key[1]));
}

int update_confirm(void)
{
    struct ab_state st;
    rmutex_lock(&lock);
    int err = !ab_disk || !from_loader() || (port.unchanged && !port.unchanged()) ? AB_E_NOSTATE
                                                                                   : ab_state_load(&io, &st, NULL);
    if (!err && st.pending == boot.slot && sysimg_damaged()) {
        err = AB_E_HASH;                        /* by hand too: what was loaded cannot be read back */
    } else if (!err && st.pending == boot.slot) {
        struct ab_state trial = st;
        st.active = st.last_good = boot.slot;
        st.pending = AB_NONE;
        st.tries = 0;
        st.slot_status[boot.slot] = AB_SLOT_GOOD;
        st.slot_version[boot.slot] = boot.version;
        st.last_result = AB_RES_OK;
        st.failed_slot = AB_NONE;
        err = ab_state_save(&io, &st);
        /* A save that failed may still have reached the disk. Put the trial back, so that a slot
         * that could not be confirmed durably is not taken for a good one. */
        if (err && ab_state_save(&io, &trial))
            kprintf("[update] cannot restore the trial state either: the boot state on disk is unknown\n");
        if (!err) {
            trial_open = false;
            last_sync();
            uint32_t from = last.attempt == boot.version ? last.attempt_from : 0;
            last.attempt = last.attempt_from = 0;
            last_set(UPDATE_LAST_CONFIRMED, boot.version, from, "");
            kprintf("[update] slot %c (version %s) confirmed healthy: it is now the active slot\n",
                    slot_char(boot.slot), VTEXT(boot.version));
        }
    } else if (!err) trial_open = false;
    if (ab_disk && from_loader()) view_refresh();
    rmutex_unlock(&lock);
    return err;
}

#ifdef UPDATE_TEST_FAKECONSOLE
/* arg NULL: ends the real console service once a second, so that init restarts it for ever.
 * Otherwise: only sits there with its name. */
static void fake_console_task(void *arg)
{
    for (;;) {
        int id;
        uint32_t serial;
        task_sleep(1000);
        if (arg || !console_service_task(&id, &serial)) continue;
        /* init marks the console essential at every start, and the kernel refuses to end such a task */
        irq_state_t f = arch_irq_save();
        if (task_alive(id, serial)) task_set_essential(id, false);
        arch_irq_restore(f);
        int r = task_kill_serial(id, serial);
        kprintf("[update] TEST BUILD: console task %d (serial %u) %s\n", id, (unsigned)serial,
                r ? "was NOT ended: this test proves nothing" : "ended");
    }
}
#endif

static void confirm_task(void *arg)
{
    uint32_t start = ticks, good_since = 0, key[2], good_key[2] = { 0, 0 };
    bool good = false;                      /* good_since and good_key are valid */
    task_sleep(1500);                       /* the filesystem is mounted by now: read the record, note a rollback */
    rmutex_lock(&lock);
    view_refresh();
    rmutex_unlock(&lock);
    for (;;) {
        task_sleep(250);
        if (!trial_open) break;
        if (healthy(key)) {
            if (!good || key[0] != good_key[0] || key[1] != good_key[1]) {    /* healthy from now, or other instances than before */
                good = true;
                good_since = ticks;
                good_key[0] = key[0]; good_key[1] = key[1];
            }
            if (ticks - good_since >= HEALTH_STABLE_MS) {
                if (!update_confirm()) break;
                /* try again; a slot that cannot be confirmed is restarted at the deadline below */
                if (!sysimg_damaged()) kprintf("[update] cannot save the boot state; slot stays on trial\n");
                good = false;
            }
        } else good = false;
        if (ticks - start > UPDATE_CONFIRM_TIMEOUT_MS) {
            if (!vfs_mounted()) kprintf("[update] the data volume is not mounted: this system cannot be confirmed\n");
            if (sysimg_damaged()) kprintf("[update] a system program in the running slot is damaged: this system cannot be confirmed\n");
            kprintf("[update] trial slot %c did not become healthy in %u s: restarting\n",
                    slot_char(boot.slot), (unsigned)(UPDATE_CONFIRM_TIMEOUT_MS / 1000));
            task_sleep(200);
            platform_reboot();
        }
    }
    task_exit();
}

/* Completed writes of the whole disk are on stable storage when this returns 0. The update code
 * calls it where the order on stable storage matters (struct ab_io.sync, and apply() below);
 * nothing flushes behind its back. */
static int disk_sync(void) { return disk->sync(disk); }

/* A system on trial that will never be confirmed, because it has no disk it can update: it restarts when the time
 * for a confirmation is over, and the loader counts the next try or goes back. */
static void deadline_task(void *arg)
{
    task_sleep(UPDATE_CONFIRM_TIMEOUT_MS);
    kprintf("[update] this trial system cannot be confirmed: restarting\n");
    task_sleep(200);
    platform_reboot();
}

void update_no_rootdev(void)
{
    static bool armed;
    const struct ab_handoff *ho = update_port.handoff();
    if (armed || !update_loader_booted() || !ho->trial) return;
    armed = true;
    task_create("updconfirm", deadline_task, NULL, 8192, 2, &console_tty);
}

/* A disk that carries a MeoOS superblock which cannot be used. It is not a plain disk: giving it
 * to the filesystem would format it. The system gets no root device from it and nothing on it is
 * written (the whole disk is closed in the block driver as well). */
static const struct blockdev *refuse_disk(const char *why)
{
    update_no_rootdev();
    kprintf("[update] %s\n", why);
    kprintf("[update] this disk is not used and not changed; the system runs without storage\n");
    port.protect_system(UINT64_MAX);
    refused_disk = true;
    return NULL;
}

bool update_loader_booted(void)
{
    const struct ab_handoff *ho = update_port.handoff();
    return ho && ho->magic == AB_HANDOFF_MAGIC && ho->crc == ab_crc32(ho, offsetof(struct ab_handoff, crc)) && ho->slot <= 1;
}

const struct blockdev *update_rootdev(const struct blockdev *d)
{
    static bool done;
    if (done) return refused_disk ? NULL : ab_disk && !partitioned ? &data_dev : d;
    done = true;
    disk = d;
    rmutex_init(&lock);
    rmutex_init(&view_lock);
    io.read = port.read;
    io.write = port.sys_write;
    io.sync = disk_sync;
    int err = 0;
    if (port.layout && port.layout(&sb, &io.state_base)) partitioned = true;
    else err = ab_super_load(&io, &sb);
    if (err == AB_E_OLDFORMAT) return refuse_disk(ab_strerror(err));
    if (err == AB_E_FORMAT) return refuse_disk("the disk's superblock (format 2) is damaged or inconsistent: rebuild the disk image with tools/c3update.py disk");
    if (err) {                                          /* plain disk: the whole of it is the filesystem */
        update_no_rootdev();
        return d;
    }
    if (!partitioned && (sb.data_off + sb.data_size > d->sectors * d->sector_size || sb.data_off % d->sector_size))
        return refuse_disk("the superblock describes a larger disk than this one: rebuild the disk image with tools/c3update.py disk");
    ab_disk = true;
    data_dev = (struct blockdev){
        .read = data_read, .write = data_write, .sync = data_sync, .release = data_release,
        .sector_size = d->sector_size, .max_count = d->max_count, .sectors = sb.data_size / d->sector_size, .flags = d->flags,
    };

    const struct ab_handoff *ho = port.handoff();
    if (ho && ho->magic == AB_HANDOFF_MAGIC && ho->crc == ab_crc32(ho, offsetof(struct ab_handoff, crc)) && ho->slot <= 1)
        boot = *ho;
    boot.name[sizeof(boot.name) - 1] = 0;

    /* From here on nothing can write the superblock or the running slot, and the filesystem
     * cannot write anywhere below the data partition. */
    if (!partitioned) {
        port.protect_system(sb.data_off);
        port.lock_readonly(AB_SUPER_OFF, AB_BLOCK);
    }                               /* partitioned: the platform's updater path reaches the slots and the state only */
    if (from_loader()) {
        port.lock_readonly(sb.slot_off[boot.slot], sb.slot_off[boot.slot] + sb.slot_size);
        kprintf("[update] running system slot %c, version %s (%s, built as version %s)%s; slot is read-only, data partition %u MB\n",
                slot_char(boot.slot), VTEXT(boot.version), boot.name, VTEXT(C3OS_SYSVER), boot.trial ? ", ON TRIAL" : "",
                (unsigned)(sb.data_size >> 20));
        if (boot.result != AB_RES_OK && boot.failed_slot <= 1)
            kprintf("[update] loader: %s (slot %c)\n", ab_result_name(boot.result), slot_char(boot.failed_slot));
        else if (boot.result != AB_RES_OK)
            kprintf("[update] loader: %s\n", ab_result_name(boot.result));
    } else {
        /* started directly, without the loader: no slot is "ours", so both stay read-only */
        port.lock_readonly(sb.slot_off[0], sb.slot_off[0] + sb.slot_size);
        port.lock_readonly(sb.slot_off[1], sb.slot_off[1] + sb.slot_size);
        kprintf("[update] A/B disk, but the kernel was not started by the stage loader: both slots read-only, updates disabled\n");
    }
    if (ab_pubkey_is_test)
        kprintf("[update] WARNING: TEST signing key baked in - NOT FOR RELEASE\n");
    if (d->flags & BLK_READONLY)
        kprintf("[update] the disk is read-only: updates cannot be installed\n");
    /* A disk that cannot flush (BLK_NO_FLUSH) is announced once, by the file system at mount;
     * "update status" says what it means for updates. */
#ifdef UPDATE_TEST_FAKECONSOLE
    /* Test build (tools/update-test.py): a system whose console service never stays up, while tasks
     * that merely carry its names are running. It must not be confirmed. */
    kprintf("[update] TEST BUILD: tasks named console, getty and sh that are not the console service; the real one is ended again and again\n");
    task_create("console", fake_console_task, NULL, 4096, 2, &console_tty);
    task_create("getty", fake_console_task, (void *)1, 4096, 2, &console_tty);
    task_create("sh", fake_console_task, (void *)1, 4096, 2, &console_tty);
#endif
#ifdef UPDATE_TEST_BOOTFAIL
    /* Test build (tools/update-test.py): a system that verifies but cannot boot */
    kprintf("[update] TEST BUILD: deliberate kernel fault during boot\n");
    __builtin_trap();
#endif
    if (from_loader()) {
        trial_open = boot.trial;
        task_create("updconfirm", confirm_task, NULL, 8192, 2, &console_tty);
    }
    return partitioned ? d : &data_dev;
}

/* ---- status ---- */
int update_status_line(char *buf, int max)
{
    struct ab_state st;
    if (!ab_disk) return ksnprintf(buf, max, "no A/B system partitions");
    if (!from_loader()) return ksnprintf(buf, max, "A/B disk, started without the loader");
    if (ab_state_load(&io, &st, NULL)) return ksnprintf(buf, max, "slot %c, version %s; boot state unreadable", slot_char(boot.slot), VTEXT(boot.version));
    if (st.pending == boot.slot)
        return ksnprintf(buf, max, "slot %c, version %s (%s), on trial", slot_char(boot.slot), VTEXT(boot.version), boot.name);
    if (st.pending <= 1)
        return ksnprintf(buf, max, "slot %c, version %s (%s); version %s installed, restart to use it",
                         slot_char(boot.slot), VTEXT(boot.version), boot.name, VTEXT(st.slot_version[st.pending]));
    if (st.last_result != AB_RES_OK && st.failed_slot <= 1)
        return ksnprintf(buf, max, "slot %c, version %s (%s); last update failed and was rolled back",
                         slot_char(boot.slot), VTEXT(boot.version), boot.name);
    return ksnprintf(buf, max, "slot %c, version %s (%s), up to date", slot_char(boot.slot), VTEXT(boot.version), boot.name);
}

static void status(void)
{
    char line[160];
    struct ab_state st;
    struct ab_image h;
    update_status_line(line, sizeof(line));
    printf("system: %s\n", line);
    if (!ab_disk) return;
    if (sysimg_damaged()) printf("running slot: DAMAGED, a system program does not match its checksum\n");
    printf("signing key: %02x%02x%02x%02x...%s\n", ab_pubkey[0], ab_pubkey[1], ab_pubkey[2], ab_pubkey[3],
           ab_pubkey_is_test ? " (TEST KEY - NOT FOR RELEASE)" : "");
    if (ab_state_load(&io, &st, NULL)) { printf("boot state: unreadable\n"); return; }
    printf("boot state: seq %u, active %c, pending %c, tries %u, last good %c\n", (unsigned)st.seq,
           slot_char(st.active), slot_char(st.pending), st.tries, slot_char(st.last_good));
    for (int s = 0; s < 2; s++) {
        bool hdr = port.read(sb.slot_off[s], &h, sizeof(h)) == 0 && ab_image_check_header(&h, sb.slot_size) == 0;
        h.name[sizeof(h.name) - 1] = 0;
        printf("slot %c: %-7s ", slot_char(s), ab_status_name(st.slot_status[s]));
        if (hdr) printf("version %s (%s), %u bytes", VTEXT(h.version), h.name, (unsigned)h.payload_size);
        else printf("no valid image");
        printf("%s%s\n", from_loader() && s == boot.slot ? "  [running, read-only]" : "",
               s == st.active ? "  [active]" : "");
    }
    printf("last loader result: %s", ab_result_name(st.last_result));
    if (st.failed_slot <= 1) printf(" (slot %c)", slot_char(st.failed_slot));
    printf("\nrefused writes to the system area since boot: %u\n", (unsigned)port.refused_writes());
    if (disk->flags & BLK_READONLY) printf("disk: read-only, updates cannot be installed\n");
    else if (disk->flags & BLK_NO_FLUSH) printf("disk: WARNING: %s\n", NO_FLUSH_NOTE);
    struct update_info info;
    /* In the first moments after boot nobody has read the record yet (confirm_task() does it after
     * 1.5 s). An installation holds "lock" for minutes and has read it, so it is not waited for. */
    if (from_loader() && !view.supported && !applying) {
        rmutex_lock(&lock);
        view_refresh();
        rmutex_unlock(&lock);
    }
    update_get_info(&info);
    printf("last update: %s\n", info.last_text);
}

/* ---- applying an update ---- */
/* An "apply" ends here when it fails. Refusals of a file that could be opened and failed
 * installations go into the record; "no such file" or "not now" would only hide the result before. */
static int fail(const char *what, const char *why)
{
    rmutex_lock(&view_lock);
    prog.percent = 0;
    strlcpy(prog.text, why, sizeof(prog.text));
    prog.state = UPDATE_FAILED;
    rmutex_unlock(&view_lock);
    if (apply_console) printf("%supdate: %s: %s\n", console_mid_line ? "\n" : "", what, why);
    console_mid_line = false;
    kprintf("[update] REJECTED %s: %s\n", what, why);
    if (apply_opened) {
        last_sync();
        if (apply_slot_changed) last.attempt = last.attempt_from = 0;   /* the slot that held a pending version is gone */
        last_set(apply_writing ? UPDATE_LAST_FAILED : UPDATE_LAST_REJECTED, apply_version, boot.version, why);
        view_refresh();
    }
    return -1;
}

/* The commit or its record failed: the new slot must not stay bootable. The image header goes first,
 * so that the loader refuses the slot even if the boot state cannot be written. Best effort: a disk
 * that refuses these writes too keeps whatever reached it, which is a complete, verified image or the
 * state "writing". buf: scratch, at least AB_BLOCK. */
static void uncommit(struct ab_state *st, int target, uint8_t *buf)
{
    memset(buf, 0, AB_BLOCK);
    bool ok = !port.sys_write(sb.slot_off[target], buf, AB_BLOCK) && !disk_sync();
    st->slot_status[target] = AB_SLOT_WRITING;
    st->slot_version[target] = 0;
    st->pending = AB_NONE;
    st->tries = 0;
    if (ab_state_save(&io, st) || !ok) kprintf("[update] cannot withdraw slot %c after the failed installation\n", slot_char(target));
}

static int apply(const char *path, bool allow_downgrade, uint32_t slow_ms, const uint8_t *approved)
{
    struct ab_state st;
    struct ab_image h, back;
    struct vstat vs;
    struct sha256 sh;
    uint8_t digest[32];
    int err, fd = -1, ret = -1;
    uint8_t *buf = NULL;

    char line[96];
    apply_version = 0;
    apply_opened = apply_writing = apply_slot_changed = false;
    say(UPDATE_VERIFYING, 0, "checking the update file");
    if (!ab_disk || !from_loader()) return fail(path, "this system does not run from an A/B slot");
    if (system_shutting_down()) return fail(path, "the system is shutting down");
    if (port.unchanged && !port.unchanged()) return fail(path, "the system disk is not the one the system started from");
    if (disk->flags & BLK_READONLY) return fail(path, "the disk is read-only");
    rmutex_lock(&lock);
    if ((err = ab_state_load(&io, &st, NULL)) != 0) { fail(path, ab_strerror(err)); goto out; }
    if (trial_open || st.pending == boot.slot) { fail(path, "the running system is still on trial; wait until it is confirmed"); goto out; }
    int target = boot.slot == AB_SLOT_A ? AB_SLOT_B : AB_SLOT_A;

    /* 1. header: complete file, right hardware, valid signature - before anything is written */
    if (vfs_stat(path, &vs) || vs.type != VT_FILE || (fd = vfs_open(path, VO_READ)) < 0) { fail(path, "cannot open the file"); goto out; }
    apply_opened = true;
    static uint8_t hdr[AB_IMG_HDR];
    if (vs.size < AB_IMG_HDR || vfs_read(fd, hdr, AB_IMG_HDR) != (int)AB_IMG_HDR) { fail(path, "truncated image (no complete header)"); goto out; }
    memcpy(&h, hdr, sizeof(h));
    if ((err = ab_image_check_header(&h, sb.slot_size)) != 0) {
        /* Disks made with smaller slots are still in use: name both sizes and the way out */
        if (err == AB_E_SIZE && h.payload_size > sb.slot_size - AB_IMG_HDR) {
            char why[80];                       /* as long as a recorded reason */
            ksnprintf(why, sizeof(why), "image of %u MB, slots of %u MB: move the disk with tools/c3update.py migrate",
                      (unsigned)(((uint64_t)h.payload_size + AB_IMG_HDR + 0xFFFFF) >> 20), (unsigned)(sb.slot_size >> 20));
            fail(path, why);
        } else {
            fail(path, ab_strerror(err));
        }
        goto out;
    }
    apply_version = h.version;
    if (approved && memcmp(hdr, approved, AB_IMG_HDR)) { fail(path, "the file changed after it was approved"); goto out; }
    if (vs.size != AB_IMG_HDR + h.payload_size) { fail(path, "truncated image (file size does not match the signed header)"); goto out; }
    if (ab_image_order(h.version, h.name, boot.version, boot.name) < 0) {
#ifdef UPDATE_DEV
        if (!allow_downgrade)
#endif
        {
            if (apply_console) printf("update: image version %s (%s) is older than the running version %s (%s)\n",
                                      VTEXT(h.version), h.name, VTEXT(boot.version), boot.name);
            fail(path, allow_downgrade ? "downgrade refused: --allow-downgrade needs a build with UPDATE_DEV=1" : "downgrade refused (older than the running version)");
            goto out;
        }
        kprintf("[update] DEV: downgrade to version %s (%s) allowed by --allow-downgrade\n", VTEXT(h.version), h.name);
    }

    /* 2. payload hash of the file */
    if (!(buf = kmalloc(CHUNK))) { fail(path, "out of memory"); goto out; }
    sha256_init(&sh);
    for (uint32_t off = 0; off < h.payload_size; ) {
        uint32_t n = h.payload_size - off < CHUNK ? h.payload_size - off : CHUNK;
        if (vfs_read(fd, buf, n) != (int)n) { fail(path, "read error"); goto out; }
        sha256_update(&sh, buf, n);
        off += n;
        prog.percent = (uint8_t)((uint64_t)off * 20 / h.payload_size);
    }
    sha256_final(&sh, digest);
    if (memcmp(digest, h.payload_sha256, 32)) { fail(path, ab_strerror(AB_E_HASH)); goto out; }
    ksnprintf(line, sizeof(line), "image verified: version %s (%s), signature and hash ok", VTEXT(h.version), h.name);
    say(UPDATE_VERIFYING, 20, line);
    apply_writing = true;

    /* Order on stable storage (each "durable" is a sync of the disk; ab_state_save() syncs itself):
     *   state says "writing", durable  ->  payload  ->  payload durable  ->  header  ->  header durable
     *   ->  read back and verify  ->  state says "pending", durable.
     * A power cut at any point leaves either a slot that the state does not offer for booting, or a
     * complete and verified one. On a disk that cannot flush (BLK_NO_FLUSH) the order is not
     * guaranteed; the loader's hash and signature check at boot still refuses an incomplete slot. */

    /* From here until the commit a restart, a power cut or a shutdown may end the installation at any
     * moment, and then nothing can be written any more. So the record says "interrupted" BEFORE the
     * slot is touched; every regular end, good or bad, replaces it. */
    if (system_shutting_down()) { fail(path, WHY_SHUTDOWN); goto out; }     /* the slot is still untouched */
    last_sync();
    if (last_set(UPDATE_LAST_FAILED, h.version, boot.version, WHY_CUT)) {
        fail(path, io_why(0, "cannot record the installation")); goto out;
    }

    /* 3. the target slot stops being bootable before its first byte changes */
    if (port.unchanged && !port.unchanged()) { fail(path, "the system disk changed"); goto out; }
    st.slot_status[target] = AB_SLOT_WRITING;
    st.slot_version[target] = 0;
    if (st.pending == target) { st.pending = AB_NONE; st.tries = 0; }
    if ((err = ab_state_save(&io, &st)) != 0) { fail(path, io_why(0, "cannot save the boot state")); goto out; }
    apply_slot_changed = true;
    memset(buf, 0, AB_BLOCK);
    if ((err = port.sys_write(sb.slot_off[target], buf, AB_BLOCK)) != 0) { fail(path, io_why(err, "cannot write the inactive slot")); goto out; }
    view_refresh();

    /* 4. payload first, header last */
    kprintf("[update] writing version %s to slot %c\n", VTEXT(h.version), slot_char(target));
    vfs_close(fd);
    if ((fd = vfs_open(path, VO_READ)) < 0 || vfs_read(fd, buf, AB_IMG_HDR) != (int)AB_IMG_HDR) { fail(path, "read error"); goto out; }
    uint32_t shown = 0;
    for (uint32_t off = 0; off < h.payload_size; ) {
        uint32_t n = h.payload_size - off < CHUNK ? h.payload_size - off : CHUNK;
        if (system_shutting_down()) { fail(path, WHY_SHUTDOWN); goto out; }     /* stops within one chunk; the slot stays "writing" */
        if (vfs_read(fd, buf, n) != (int)n) { fail(path, io_why(0, "read error")); goto out; }
        memset(buf + n, 0, (AB_BLOCK - n % AB_BLOCK) % AB_BLOCK);
        if ((err = port.sys_write(sb.slot_off[target] + AB_IMG_HDR + off, buf, (n + AB_BLOCK - 1) / AB_BLOCK * AB_BLOCK)) != 0) {
            fail(path, io_why(err, "write error on the inactive slot")); goto out;
        }
        off += n;
        uint32_t pct = (uint32_t)((uint64_t)off * 100 / h.payload_size);
        prog.percent = (uint8_t)(20 + pct * 60 / 100);
        if (pct >= shown + 10 || off == h.payload_size) {
            shown = pct;
            ksnprintf(line, sizeof(line), "writing slot %c: %u%%", slot_char(target), (unsigned)pct);
            say(UPDATE_WRITING, 20 + (int)pct * 60 / 100, line);
        }
        if (slow_ms) task_sleep(slow_ms);
    }
    if ((err = disk_sync()) != 0) { fail(path, io_why(err, "cannot flush the inactive slot to the disk")); goto out; }
    if ((err = port.sys_write(sb.slot_off[target], hdr, AB_IMG_HDR)) != 0 || (err = disk_sync()) != 0) {
        fail(path, io_why(err, "write error on the inactive slot")); goto out;
    }

    /* 5. read the slot back: header, signature, hash */
    ksnprintf(line, sizeof(line), "checking what was written to slot %c", slot_char(target));
    say(UPDATE_CHECKING, 85, line);
    if ((err = ab_slot_verify(&io, &sb, target, &back, buf, CHUNK, NULL)) != 0 || memcmp(&back, &h, sizeof(h))) {
        fail(path, err ? ab_strerror(err) : "slot does not match the image after writing"); goto out;
    }
    ksnprintf(line, sizeof(line), "slot %c verified after writing", slot_char(target));
    say(UPDATE_CHECKING, 95, line);

    /* 6. the commit point: one boot state write makes the slot pending. A shutdown that began
     * before it leaves the slot "writing": the user asked for the old system to go down, not for a
     * new one to come up. */
    if (system_shutting_down()) { fail(path, WHY_SHUTDOWN); goto out; }
    if (port.unchanged && !port.unchanged()) { fail(path, "the system disk changed"); goto out; }
    st.slot_status[target] = AB_SLOT_PENDING;
    st.slot_version[target] = h.version;
    st.pending = (uint8_t)target;
    st.tries = AB_TRIES;
    if ((err = ab_state_save(&io, &st)) != 0) {
        uncommit(&st, target, buf);
        fail(path, io_why(0, "cannot save the boot state")); goto out;
    }
    kprintf("[update] version %s installed in slot %c, pending (%d tries)\n", VTEXT(h.version), slot_char(target), AB_TRIES);
    last_sync();
    last.attempt = h.version;
    last.attempt_from = boot.version;
    if (last_set(UPDATE_LAST_INSTALLED, h.version, boot.version, "")) {
        uncommit(&st, target, buf);
        fail(path, io_why(0, "cannot record the installation")); goto out;
    }
    view_refresh();
    ksnprintf(line, sizeof(line), "installed. Restart to try slot %c; it becomes active once the new system is confirmed healthy.", slot_char(target));
    say(UPDATE_DONE, 100, line);
    ret = 0;
out:
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
    rmutex_unlock(&lock);
    return ret;
}

/* ---- interface for apps (include/update.h) ---- */
int update_get_info(struct update_info *out)
{
    memset(out, 0, sizeof(*out));
    out->slot = out->pending = AB_NONE;
    out->test_key = ab_pubkey_is_test;
    out->ab_disk = ab_disk;
    if (!ab_disk || !from_loader()) {
        strlcpy(out->last_text, !ab_disk ? "This disk has no system slots; updates are not available."
                : "The system was started without the boot loader; updates are not available.", sizeof(out->last_text));
        return 0;
    }
    rmutex_lock(&view_lock);
    if (view.supported) *out = view;
    rmutex_unlock(&view_lock);
    out->damaged = sysimg_damaged();           /* not in the snapshot: it can turn true at any time */
    if (!out->supported) {                      /* the first moments after boot, before the record was read */
        out->supported = 1;
        out->slot = boot.slot;
        out->version = boot.version;
        out->trial = trial_open;
        strlcpy(out->name, boot.name, sizeof(out->name));
    }
    return 0;
}

void update_get_progress(struct update_progress *out)
{
    rmutex_lock(&view_lock);
    *out = prog;
    rmutex_unlock(&view_lock);
    if (!applying && out->state != UPDATE_DONE && out->state != UPDATE_FAILED) out->state = UPDATE_IDLE;
}

static void apply_task(void *arg)
{
    /* The installer writes the record and reads the file as root, whoever asked for it: what it may
     * install was decided in update_apply_start(). */
    current_task->uid = current_task->gid = 0;
    apply(apply_path, false, 0, apply_needs_approval ? approved_hdr : NULL);
    applying = false;
    task_exit();
}

/* Read the header of the image at path as the caller sees the file and check it. True: hdr holds it and target
 * what an administrator approves for it, "sha256:" and the hash of the header. */
static bool header_target(const char *path, uint8_t hdr[AB_IMG_HDR], char target[SESSION_ADMIN_TARGET_MAX])
{
    static const char hex[] = "0123456789abcdef";
    struct ab_image h;
    struct vstat vs;
    struct sha256 sh;
    uint8_t digest[32];
    int fd;

    if (vfs_stat(path, &vs) || vs.type != VT_FILE || (fd = vfs_open(path, VO_READ)) < 0) return false;
    bool whole = vfs_read(fd, hdr, AB_IMG_HDR) == (int)AB_IMG_HDR;
    vfs_close(fd);
    memcpy(&h, hdr, sizeof(h));
    if (!whole || !ab_disk || ab_image_check_header(&h, sb.slot_size)) return false;
    sha256_init(&sh);
    sha256_update(&sh, hdr, AB_IMG_HDR);
    sha256_final(&sh, digest);
    strlcpy(target, "sha256:", SESSION_ADMIN_TARGET_MAX);
    for (int i = 0; i < 32; i++) {
        target[7 + 2 * i] = hex[digest[i] >> 4];
        target[8 + 2 * i] = hex[digest[i] & 15];
    }
    target[7 + 64] = 0;
    return true;
}

/* Use up the administrator's consent to exactly the header of the image at path. 0: approved_hdr holds what
 * may be installed (zeros if the file has no valid header: the installer then refuses it and records why).
 * VE_ACCES: the header is good and nobody approved it. */
static int take_approval(const char *path)
{
    char target[SESSION_ADMIN_TARGET_MAX];
    if (!header_target(path, approved_hdr, target)) {
        memset(approved_hdr, 0, sizeof(approved_hdr));
        return 0;
    }
    return user_consent_hook && user_consent_hook(SESSION_ADMIN_UPDATE_INSTALL, target) ? 0 : VE_ACCES;
}

int update_apply_start(const char *path)
{
    /* A process needs an administrator's consent, root or not. The consent belongs to the calling task,
     * so it is used here and not in the installer's task. A kernel task must be root. */
    bool process = current_task->proc != NULL;
    if (!process && current_task->uid != 0) return VE_ACCES;
    if (!claim_apply()) return VE_EXIST;
    int err = process ? take_approval(path) : 0;
    if (err) { applying = false; return err; }
    apply_needs_approval = process;
    apply_console = false;
    strlcpy(apply_path, path, sizeof(apply_path));
    say(UPDATE_VERIFYING, 0, "checking the update file");
    if (task_create("updapply", apply_task, NULL, 16384, 2, &console_tty) < 0) { applying = false; return VE_NOMEM; }
    return 0;
}

int update_restart(void)
{
    /* who may ask for it from a program is decided by the system call (proc/sys_c3.c) */
    if (!current_task->proc && current_task->uid != 0) return VE_ACCES;
    if (applying) return VE_EXIST;              /* never cut an installation short */
    kprintf("[update] restart requested\n");
    system_shutdown_request(true);              /* a program asks for the person: the open apps are asked first */
    return 0;
}

/* ---- tests and tools ---- */
static int verify_slots(void)
{
    struct ab_image h;
    uint8_t *buf = kmalloc(CHUNK);
    int bad = 0;
    if (!ab_disk || !buf) { kfree(buf); printf("update: no A/B system partitions\n"); return -1; }
    for (int s = 0; s < 2; s++) {
        int err = ab_slot_verify(&io, &sb, s, &h, buf, CHUNK, NULL);
        if (err) printf("slot %c: %s\n", slot_char(s), ab_strerror(err));
        else printf("slot %c: ok, version %s, signature and hash verified\n", slot_char(s), VTEXT(h.version));
        if (err && from_loader() && s == boot.slot) bad = 1;
    }
    kfree(buf);
    return -bad;
}

/* Tries every way there is to write the system area; each must be refused by the block driver */
static int write_protect_test(void)
{
    static uint8_t junk[AB_BLOCK];
    int leaks = 0;
    if (!ab_disk || !from_loader()) { printf("update: this system does not run from an A/B slot\n"); return -1; }
    memset(junk, 0x5a, sizeof(junk));
    uint64_t run = sb.slot_off[boot.slot], other = sb.slot_off[1 - boot.slot];
    uint64_t last = sb.data_off + sb.data_size - AB_BLOCK;      /* the last block of the disk's data partition: above 4 GB on a large disk */
    /* On a partitioned disk the file system's device cannot name a slot: an offset on it is data */
    const struct blockdev *fs = partitioned ? NULL : disk;
    struct { const char *what; int r; } t[] = {
        { "updater path -> running slot",             port.sys_write(run + AB_IMG_HDR, junk, AB_BLOCK) },
        { "updater path -> start of the disk",        port.sys_write(AB_SUPER_OFF, junk, AB_BLOCK) },
        { "updater path -> data partition",           port.sys_write(sb.data_off, junk, AB_BLOCK) },
        { "updater path -> end of the data partition", port.sys_write(last, junk, AB_BLOCK) },
        { "updater path -> wrapped address",          port.sys_write(0xFFFFFFFFFFFFF000ull, junk, AB_BLOCK) },
    };
    struct { const char *what; int r; } f[] = {
        { "filesystem device -> running slot",        fs ? blk_write_bytes(disk, run + AB_IMG_HDR, junk, AB_BLOCK) : -1 },
        { "filesystem device -> start of running slot", fs ? blk_write_bytes(disk, run, junk, AB_BLOCK) : -1 },
        { "filesystem device -> inactive slot",       fs ? blk_write_bytes(disk, other, junk, AB_BLOCK) : -1 },
        { "filesystem device -> boot state",          fs ? blk_write_bytes(disk, AB_STATE_OFF(0), junk, AB_BLOCK) : -1 },
        { "filesystem device -> superblock",          fs ? blk_write_bytes(disk, AB_SUPER_OFF, junk, AB_BLOCK) : -1 },
        { "filesystem device -> wrapped address",     blk_write_bytes(disk, 0xFFFFFFFFFFFFF000ull, junk, AB_BLOCK) },
        { "data partition -> past its end",           fs ? blk_write_bytes(&data_dev, sb.data_size, junk, AB_BLOCK) : -1 },
        { "data partition -> wrapped address",        fs ? blk_write_bytes(&data_dev, 0xFFFFFFFFFFFFF000ull, junk, AB_BLOCK) : -1 },
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        printf("  %-42s %s\n", t[i].what, t[i].r ? "refused" : "WRITTEN (BUG)");
        if (!t[i].r) leaks++;
    }
    for (unsigned i = 0; fs && i < sizeof(f) / sizeof(f[0]); i++) {
        printf("  %-42s %s\n", f[i].what, f[i].r ? "refused" : "WRITTEN (BUG)");
        if (!f[i].r) leaks++;
    }
    /* Not a write: the last block of the disk through the updater's read path. On a disk over 4 GB
     * this shows that a 64-bit address reaches the device. */
    bool top = port.read(last, junk, AB_BLOCK) == 0;
    printf("  read of the disk's last block, at %u MB: %s\n", (unsigned)(last >> 20), top ? "ok" : "FAILED");
    if (!top) leaks++;
    printf("wptest: %s\n", leaks ? "FAILED" : "all writes refused");
    return leaks ? -1 : 0;
}

#define UPD_DIR "/var/upd"            /* where update images wait, for "update check" and the Settings app */

/* "update check": one line for each image in UPD_DIR. Writes into path the newest one that is newer than the
 * running system; "" if there is none. -1 on a system without slots. */
static int check(char path[VPATH_MAX], bool quiet)
{
    char target[SESSION_ADMIN_TARGET_MAX];
    struct vdirent de;
    struct ab_image h;
    uint32_t best = boot.version;
    char best_name[sizeof(h.name)];
    strlcpy(best_name, boot.name, sizeof(best_name));
    path[0] = 0;
    if (!ab_disk || !from_loader()) { printf("update: this system does not run from an A/B slot\n"); return -1; }
    uint8_t *hdr = kmalloc(AB_IMG_HDR);
    PATH_BUF(file);
    int dir = hdr && file ? vfs_opendir(UPD_DIR) : -1;
    if (!quiet) printf("running: version %s (%s), slot %c\n", VTEXT(boot.version), boot.name, slot_char(boot.slot));
    while (dir >= 0 && vfs_readdir(dir, &de) == 1) {
        size_t n = strlen(de.name);
        if (de.type != VT_FILE || n < 5 || strcmp(de.name + n - 4, ".upd")) continue;
        ksnprintf(file, VPATH_MAX, UPD_DIR "/%s", de.name);
        if (!header_target(file, hdr, target)) {
            if (!quiet) printf("%s: not a valid update image\n", file);
            continue;
        }
        memcpy(&h, hdr, sizeof(h));
        h.name[sizeof(h.name) - 1] = 0;
        int order = ab_image_order(h.version, h.name, boot.version, boot.name);
        if (!quiet) printf("%s: version %s (%s), %s\n", file, VTEXT(h.version), h.name,
                           order > 0 ? "newer" : order < 0 ? "older" : "running");
        if (ab_image_order(h.version, h.name, best, best_name) > 0) {
            best = h.version;
            strlcpy(best_name, h.name, sizeof(best_name));
            strlcpy(path, file, VPATH_MAX);
        }
    }
    if (dir >= 0) vfs_close(dir);
    kfree(hdr);
    if (!quiet && !path[0]) printf("no newer update in " UPD_DIR "\n");
    return 0;
}

/* Somebody other than root installs with an administrator's approval of exactly this image, asked on the
 * terminal as a program asks in a dialog. True: hdr holds the approved header. */
static bool ask_approval(const char *path, uint8_t hdr[AB_IMG_HDR])
{
    char target[SESSION_ADMIN_TARGET_MAX];
    if (!header_target(path, hdr, target)) {
        memset(hdr, 0, AB_IMG_HDR);     /* the installer refuses it and says why */
        return true;
    }
    return shell_ask_admin(current_task->tty, SESSION_ADMIN_UPDATE_INSTALL, target) &&
           user_consent_hook && user_consent_hook(SESSION_ADMIN_UPDATE_INSTALL, target);
}

APP_DEFINE(update, "status | check | apply [<file>] [-r] [--allow-downgrade] | verify | confirm | fetch <name> <file> | wptest",
           "system updates: A/B slots, signed images, rollback", 0, 16384)
{
    const char *op = argc > 1 ? argv[1] : "status";
    if (!strcmp(op, "status")) { status(); return 0; }
    if (!strcmp(op, "check")) {
        char path[VPATH_MAX];
        return check(path, false) ? 1 : 0;
    }
    if (!strcmp(op, "apply")) {
        bool restart = false, down = false;
        uint32_t slow = 0;
        char path[VPATH_MAX];
        int i = 2;
        if (argc > 2 && argv[2][0] != '-') strlcpy(path, argv[i++], sizeof(path));
        else if (check(path, true)) return 1;
        else if (!path[0]) { printf("update: no newer update in " UPD_DIR "\n"); return 1; }
        else printf("update: installing %s\n", path);
        for (; i < argc; i++) {
            if (!strcmp(argv[i], "-r")) restart = true;
            else if (!strcmp(argv[i], "--allow-downgrade")) down = true;
            else if (!strcmp(argv[i], "--slow") && i + 1 < argc) slow = (uint32_t)atoi(argv[++i]);    /* tests: ms per 64 KB */
            else return USAGE;
        }
        uint8_t *hdr = NULL;
        uint16_t uid = current_task->uid;
        if (uid) {                      /* asked before the installation is claimed: a password takes a while */
            if (!(hdr = kmalloc(AB_IMG_HDR))) { printf("update: out of memory\n"); return 1; }
            if (!ask_approval(path, hdr)) { kfree(hdr); return 1; }
        }
        if (!claim_apply()) { kfree(hdr); printf("update: another update is being installed\n"); return 1; }
        apply_console = true;
        current_task->uid = 0;          /* the approval is the right to install this one image */
        int r = apply(path, down, slow, hdr);
        current_task->uid = uid;
        apply_console = false;
        applying = false;
        kfree(hdr);
        if (!r && restart) { printf("update: restarting\n"); task_sleep(300); system_shutdown(true); }
        return r ? 1 : 0;
    }
    if (current_task->uid != 0) { printf("update: only root may do that\n"); return 1; }
    if (!strcmp(op, "verify")) return verify_slots() ? 1 : 0;
    if (!strcmp(op, "wptest")) return write_protect_test() ? 1 : 0;
    if (!strcmp(op, "confirm")) {
        if (!trial_open) { printf("update: nothing to confirm\n"); return 0; }
        int err = update_confirm();
        if (err && sysimg_damaged()) printf("update: a system program in the running slot is damaged; the trial is not confirmed\n");
        else if (err) printf("update: %s\n", ab_strerror(err));
        return err ? 1 : 0;
    }
    if (!strcmp(op, "fetch") && argc == 4) {
        if (!port.fetch) { printf("update: this platform has no host file channel\n"); return 1; }
        return port.fetch(argv[2], argv[3]) ? 1 : 0;
    }
    return USAGE;
}
