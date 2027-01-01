/* kernel/disk_mount.c: what happens to the mounted volumes of a disk that was pulled out. The disk list, the VFS
 * and the scheduler are stand-ins; the task it starts is run here for a scripted number of waits. */
#include <setjmp.h>
#include <stdlib.h>
#include "../../kernel/disk_mount.c"
#include "test.h"

/* ---- the disks and the file system ---- */
static struct { bool gone, busy; int closed, unmounted; } disk[3];
static uint32_t disk_of(const struct disk_volume *v) { return (uint32_t)(uintptr_t)v->entry; }

int disk_volume_open(uint32_t id, uint64_t first, uint64_t count, struct disk_volume *out)
{
    *out = (struct disk_volume){ .entry = (void *)(uintptr_t)id, .first = first,
                                 .dev = { .sector_size = 512, .sectors = count } };
    return 0;
}
void disk_volume_close(struct disk_volume *v) { disk[disk_of(v)].closed++; v->entry = NULL; }
bool disk_volume_gone(const struct disk_volume *v) { return disk[disk_of(v)].gone; }
int disk_info_get(uint32_t id, struct disk_info *out) { *out = (struct disk_info){ .id = id, .sectors = 1000 }; return 0; }
int disk_inspect(uint32_t id, struct disk_scan *s, struct gpt_table *t)
{
    memset(s, 0, sizeof(*s));
    s->table = SCAN_NO_TABLE;
    return 0;
}
static bool fat_stick;
int senfs_probe(const struct senfs_bdev *dev, const struct senfs_mem *mem, struct senfs_probe_info *out)
{
    *out = (struct senfs_probe_info){ .kind = fat_stick ? 0 : SENFS_PROBE_SENFS, .label = "stick" };
    return 0;
}
int fatvol_label(const struct blockdev *dev, char *out)
{
    if (!fat_stick) return -22;
    strcpy(out, "FAT");
    return 0;
}
static int mounts_made;
static uint32_t mounted_flags;
int vfs_mount_volume(const struct blockdev *d, const char *name, char *at)
{
    mounted_flags = d->flags;
    snprintf(at, VPATH_MAX, "/volumes/%s %d", name, ++mounts_made);
    return 0;
}
/* The volumes are mounted in the order of the disks, so the number in the path names the disk */
int vfs_unmount_volume(const char *at)
{
    int id = at[strlen(at) - 1] - '0';
    if (disk[id].busy) return VE_BUSY;
    disk[id].unmounted++;
    return 0;
}

static int ejected[3];                          /* what the list was last told: 1 ejected, -1 mounted */
void disk_set_ejected(uint32_t id, bool on) { ejected[id] = on ? 1 : -1; }

/* ---- the kernel ---- */
void *kmalloc_owner(size_t n, int owner) { return malloc(n); }
void kfree(void *p) { free(p); }
size_t disk_test_strlcpy(char *d, const char *s, size_t n) { return (size_t)snprintf(d, n, "%s", s); }
static int held;
void rmutex_lock(struct rmutex *m) { m->depth++; held++; }
void rmutex_unlock(struct rmutex *m) { m->depth--; held--; }
void sem_init(sem_t *s, int count) { s->count = count; }
void sem_post(sem_t *s) { s->count++; }

static void (*task)(void *);
static bool no_task;
int task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty)
{
    if (no_task) return -1;
    task = fn;
    return 5;
}

/* The task's waits: each one runs the next step of a script, the last one leaves the task */
static jmp_buf out;
static void (*step[4])(void);
static unsigned waits, steps;
static bool timed[4];
static void task_waits(bool with_timeout)
{
    CHECK(held == 0);                           /* nothing is held while the task sleeps */
    if (waits == steps) longjmp(out, 1);
    timed[waits] = with_timeout;
    step[waits++]();
}
void sem_wait(sem_t *s) { task_waits(false); if (s->count) s->count--; }
bool sem_wait_timeout(sem_t *s, uint32_t ms) { CHECK(ms == RETRY_MS); task_waits(true); return false; }

static void run(unsigned n)
{
    waits = 0;
    steps = n;
    if (!setjmp(out)) task(NULL);
}

static void pull_both(void) { disk[1].gone = disk[2].gone = true; disk_mounts_left(); }
static void nothing(void) { }
static void last_file_closed(void)
{
    CHECK(disk[1].unmounted == 1 && !disk[2].unmounted);
    disk[2].busy = false;
}

int main(void)
{
    SECTION("no task: only the next disk call lets go");
    no_task = true;
    disk_mounts_init();
    disk_mounts_left();                         /* nobody to wake */
    CHECK(!task && !left.count);
    CHECK(disk_mount(1, 0) == 0);
    disk[1].gone = true;
    struct c3_volume v;
    CHECK(!disk_volume_at(0, &v) && disk[1].unmounted == 1 && disk[1].closed == 1);

    SECTION("an idle volume goes at once, a busy one when its file is closed");
    memset(disk, 0, sizeof(disk));
    mounts_made = 0;
    no_task = false;
    disk_mounts_init();
    CHECK(task != NULL);
    CHECK(disk_mount(1, 0) == 0 && disk_mount(2, 0) == 0);
    disk[2].busy = true;
    step[0] = pull_both;
    step[1] = nothing;
    step[2] = last_file_closed;
    step[3] = nothing;
    run(4);
    CHECK(waits == 4);
    CHECK(!timed[0] && timed[1] && timed[2] && !timed[3]);      /* retries only while something is busy */
    CHECK(disk[1].unmounted == 1 && disk[1].closed == 1);
    CHECK(disk[2].unmounted == 1 && disk[2].closed == 1);
    CHECK(!disk_volume_at(0, &v));
    CHECK(ejected[1] == -1 && ejected[2] == -1);                /* pulled is not ejected */

    SECTION("a FAT32 volume is read-only, whatever the drive allows");
    memset(disk, 0, sizeof(disk));
    mounts_made = 0;
    fat_stick = true;
    CHECK(disk_mount(1, 0) == 0 && (mounted_flags & BLK_READONLY));
    CHECK(disk_volume_at(0, &v) && (v.flags & C3_VOLUME_READONLY) && !strcmp(v.at, "/volumes/FAT 1"));
    CHECK(disk_unmount(1, 0) == 0);
    fat_stick = false;

    SECTION("eject tells the disk list, a busy one does not");
    memset(disk, 0, sizeof(disk));
    memset(ejected, 0, sizeof(ejected));
    mounts_made = 0;
    CHECK(disk_mount(1, 0) == 0 && ejected[1] == -1);
    disk[1].busy = true;
    CHECK(disk_unmount(1, 0) == VE_BUSY && ejected[1] == -1);
    disk[1].busy = false;
    CHECK(disk_unmount(1, 0) == 0 && ejected[1] == 1);
    CHECK(disk_unmount(2, 0) == -22 && !ejected[2]);            /* nothing was mounted */
    return test_end("diskmount_test");
}
