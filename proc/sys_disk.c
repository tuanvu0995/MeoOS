/* The disk calls (include/disk_abi.h), for system programs. What may be done is decided in kernel/disks.c. */
#include "proc.h"
#include "disks.h"
#include "disk_abi.h"
#include "disk_service.h"
#include "gpt.h"
#include "c3os_syscall.h"

/* The work memory of a look at one disk */
struct look { struct disk_scan s; struct gpt_table t; };

_Static_assert((int)C3_BUS_VIRTIO == DISK_VIRTIO && (int)C3_BUS_SATA == DISK_SATA, "C3_BUS_* follows enum disk_bus");
_Static_assert((int)C3_FS_UNKNOWN == FS_UNKNOWN && (int)C3_FS_REFS == FS_REFS, "C3_FS_* follows enum scan_fs");

static uint8_t table_of(const struct disk_scan *s)
{
    switch (s->table) {
    case SCAN_GPT:       return C3_TABLE_GPT;
    case SCAN_NO_TABLE:  return C3_TABLE_NONE;
    case SCAN_MBR:       return C3_TABLE_MBR;
    case SCAN_BAD_TABLE: return C3_TABLE_DAMAGED;
    default:             return C3_TABLE_UNREADABLE;
    }
}

/* For every program: the folders are listed in /volumes anyway, and a move or the Trash needs to know them */
static long sys_volumes(struct proc *p, const uint64_t *a)
{
    int max = (int)a[1];
    if (max < 0) return -C3_EINVAL;
    struct c3_volume v;
    long n = 0;
    for (; n < max && disk_volume_at((unsigned)n, &v); n++)
        if (copy_to_user(p, a[0] + (uint64_t)n * sizeof(v), &v, sizeof(v))) return -C3_EFAULT;
    return n;
}

static long sys_disk_check(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    if (a[0] == C3_CHECK_CANCEL) return disk_check_cancel();
    if (a[0] == C3_CHECK_STATE) {
        struct c3_disk_check out;
        int r = disk_check_state(&out);
        if (r) return r;
        return copy_to_user(p, a[2], &out, sizeof(out)) ? -C3_EFAULT : 0;
    }
    if (a[0] != C3_CHECK_START) return -C3_EINVAL;
    char at[48];
    long n = strncpy_from_user(p, at, a[1], sizeof(at));
    if (n < 0) return n;
    return disk_check_start(at);
}

static long sys_disks(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    int max = (int)a[1];
    if (max < 0) return -C3_EINVAL;
    struct look *l = kmalloc_owner(sizeof(*l), OWNER_KERNEL);
    if (!l) return -C3_ENOMEM;
    struct disk_info d;
    long n = 0;
    for (; n < max && !disk_info_at((unsigned)n, &d); n++) {
        struct c3_disk out = { .id = d.id, .change = d.change, .sector_size = d.sector_size,
                               .size = d.sectors * d.sector_size, .bus = (uint8_t)d.bus };
        size_t serial = strlen(d.serial), tail = serial < sizeof(out.serial_tail) ? serial : sizeof(out.serial_tail);
        memcpy(out.serial_tail, d.serial + serial - tail, tail);
        if (d.flags & DISK_F_SYSTEM) out.flags |= C3_DISK_SYSTEM;
        if (d.flags & DISK_F_REMOVABLE) out.flags |= C3_DISK_EXTERNAL;
        if (d.flags & DISK_F_READONLY) out.flags |= C3_DISK_READONLY;
        if (d.ejected) out.flags |= C3_DISK_EJECTED;
        out.table = C3_TABLE_UNREADABLE;
        out.lock = C3_LOCK_UNREADABLE;
        if (!disk_inspect(d.id, &l->s, &l->t)) {
            out.table = table_of(&l->s);
            out.nparts = (uint8_t)l->s.nparts;
            disk_erase_verdict(d.id, &l->s, &out.lock, &out.warning);
        }
        ksnprintf(out.name, sizeof(out.name), "disk%u", (unsigned)n);
        ksnprintf(out.model, sizeof(out.model), "%s", d.model);
        if (copy_to_user(p, a[0] + (uint64_t)n * sizeof(out), &out, sizeof(out))) { n = -C3_EFAULT; break; }
    }
    kfree(l);
    return n;
}

/* The scanner does not know SenFS: the type of the partition says what the app offers to mount, and the probe at
 * mount time decides. A volume over a whole disk shows as unknown contents. */
static bool senfs_type(const struct gpt_table *t, unsigned i) { return !memcmp(t->part[i].type, gpt_type_senfs, 16); }

static long sys_disk_parts(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    int max = (int)a[2];
    if (max < 0) return -C3_EINVAL;
    uint32_t id = (uint32_t)a[0];
    struct look *l = kmalloc_owner(sizeof(*l), OWNER_KERNEL);
    if (!l) return -C3_ENOMEM;
    struct disk_info d;
    long r = disk_info_get(id, &d) || disk_inspect(id, &l->s, &l->t) ? -C3_ENODEV : 0;
    bool gpt = !r && l->s.table == SCAN_GPT;
    /* without a table: one entry for the disk as a whole */
    unsigned count = r ? 0 : l->s.table == SCAN_NO_TABLE ? 1 : l->s.nparts;
    for (unsigned i = 0; i < count && (int)i < max; i++) {
        struct c3_part out = { .size = d.sectors * d.sector_size, .fs = (uint8_t)l->s.whole,
                               .flags = l->s.whole_windows ? C3_PART_WINDOWS : 0 };
        if (l->s.table != SCAN_NO_TABLE) {
            const struct scan_part *s = &l->s.part[i];
            out.part = gpt ? l->t.part[i].slot + 1 : i + 1;
            out.start = s->first * d.sector_size;
            out.size = s->sectors * d.sector_size;
            out.fs = (uint8_t)s->fs;
            if (s->windows_boot || s->windows_install) out.flags |= C3_PART_WINDOWS;
            if (gpt) {
                memcpy(out.type, l->t.part[i].type, sizeof(out.type));
                gpt_name(&l->t.part[i], out.name, sizeof(out.name));
                if (senfs_type(&l->t, i)) out.fs = C3_FS_SENFS;
            }
        }
        if (disk_mount_path(id, out.part, out.at, sizeof(out.at))) {
            out.flags |= C3_PART_MOUNTED;
            out.fs = C3_FS_SENFS;
        }
        if (copy_to_user(p, a[1] + (uint64_t)i * sizeof(out), &out, sizeof(out))) { r = -C3_EFAULT; break; }
        r = i + 1;
    }
    kfree(l);
    return r;
}

static long sys_disk_mount(struct proc *p, const uint64_t *a)
{
    return p->is_system ? disk_mount((uint32_t)a[0], (uint32_t)a[1]) : -C3_EACCES;
}

static long sys_disk_unmount(struct proc *p, const uint64_t *a)
{
    return p->is_system ? disk_unmount((uint32_t)a[0], (uint32_t)a[1]) : -C3_EACCES;
}

static bool is_disks_app(const struct proc *p) { return p && p->is_system && !p->helper && !strcmp(p->app_id, "disks"); }

bool disk_caller_is_disks_app(void) { return is_disks_app(current_task->proc); }

static long sys_disk_erase(struct proc *p, const uint64_t *a)
{
    if (!is_disks_app(p)) return -C3_EACCES;
    char label[32];
    long n = strncpy_from_user(p, label, a[2], sizeof(label));
    if (n < 0) return n;
    return disk_erase_start((uint32_t)a[0], (uint32_t)a[1], label, current_task->uid, current_task->gid);
}

static bool is_installer(const struct proc *p) { return p && p->is_system && !p->helper && !strcmp(p->app_id, "installer"); }

static long sys_disk_install(struct proc *p, const uint64_t *a)
{
    if (!is_installer(p)) return -C3_EACCES;
    if (a[0] == C3_INSTALL_START || a[0] == C3_INSTALL_KEEP)
        return disk_install_start((uint32_t)a[1], (uint32_t)a[2], a[0] == C3_INSTALL_KEEP);
    if (a[0] == C3_INSTALL_RESTART) {
        struct c3_disk_job job;
        if (disk_install_state(&job) || job.running || job.error) return -C3_EPERM;
        system_shutdown_request(true);
        return 0;
    }
    if (a[0] == C3_INSTALL_REPORT) {
        struct c3_disk_report *report = kmalloc_owner(sizeof(*report), OWNER_KERNEL);
        if (!report) return -C3_ENOMEM;
        long r = disk_install_report((uint32_t)a[1], report);
        if (!r && copy_to_user(p, a[3], report, sizeof(*report))) r = -C3_EFAULT;
        kfree(report);
        return r;
    }
    if (a[0] != C3_INSTALL_CHECK) return -C3_EINVAL;
    struct c3_install out;
    int r = disk_install_check((uint32_t)a[1], &out);
    if (r) return r;
    return copy_to_user(p, a[3], &out, sizeof(out)) ? -C3_EFAULT : 0;
}

static long sys_disk_job(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EACCES;
    struct c3_disk_job out;
    int r = disk_install_state(&out);
    if (r) r = disk_erase_state(&out);
    if (r) return r;
    return copy_to_user(p, a[0], &out, sizeof(out)) ? -C3_EFAULT : 0;
}

SYSCALL(C3_volumes, PERM_NONE, sys_volumes);
SYSCALL(C3_disks, PERM_NONE, sys_disks);
SYSCALL(C3_disk_parts, PERM_NONE, sys_disk_parts);
SYSCALL(C3_disk_mount, PERM_NONE, sys_disk_mount);
SYSCALL(C3_disk_unmount, PERM_NONE, sys_disk_unmount);
SYSCALL(C3_disk_erase, PERM_NONE, sys_disk_erase);
SYSCALL(C3_disk_check, PERM_NONE, sys_disk_check);
SYSCALL(C3_disk_job, PERM_NONE, sys_disk_job);
SYSCALL(C3_disk_install, PERM_NONE, sys_disk_install);
