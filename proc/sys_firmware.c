/* System calls that install and remove device firmware (include/c3os_syscall.h, docs/drivers/firmware.md). Firmware is fed
 * to hardware by the kernel, so root does it, or a program with an administrator's consent to exactly this file
 * under exactly this name, and only for a name a driver has asked for. */
#include "kernel.h"
#include "vfs.h"
#include "pathbuf.h"
#include "proc.h"
#include "perm.h"
#include "c3os_syscall.h"
#include "firmware.h"
#include "session.h"
#include "sha256.h"
#include <string.h>

static long refuse(struct proc *p, uint64_t why_at, uint64_t max, const char *why)
{
    size_t n = strlen(why) + 1;
    if (why_at && max >= n && copy_to_user(p, why_at, why, n)) return -C3_EFAULT;
    return -C3_EPERM;
}

/* The consent is for these bytes: they are read once, into the kernel, and what is hashed is what is kept */
static bool consented(const uint8_t *data, size_t len, const char *name)
{
    if (!current_task->uid) return true;
    if (!firmware_wanted(name)) return false;       /* the dialog says which device it is for */
    char target[SESSION_ADMIN_TARGET_MAX] = "sha256:";
    struct sha256 s;
    uint8_t d[32];
    sha256_init(&s);
    sha256_update(&s, data, len);
    sha256_final(&s, d);
    for (unsigned i = 0; i < sizeof(d); i++) ksnprintf(target + 7 + 2 * i, 3, "%02x", d[i]);
    ksnprintf(target + 71, sizeof(target) - 71, " %s", name);
    return session_admin_use("firmware-install", target) == 1;
}

static const char *why_of(int e)
{
    return e == VE_NOENT ? "no such file" : e == VE_INVAL ? "the file is empty or too large" :
           e == VE_NOMEM ? "no memory" : e == VE_NOSPC ? "the disk is full" : "cannot write or read the file";
}

static long sys_firmware_install(struct proc *p, const uint64_t *a)
{
    if (!p->is_system || p->helper || proc_confined(p)) return -C3_EACCES;
    char name[FIRMWARE_NAME_MAX] = "";
    PATH_BUF(path);
    if (!path) return -C3_ENOMEM;
    long r = user_path(p, a[0], path, PERM_ACC_READ, PATH_AS_WRITTEN);
    if (r >= 0) r = strncpy_from_user(p, name, a[1], sizeof(name));
    if (r < 0) return r;
    if (!firmware_name_ok(name)) return refuse(p, a[2], a[3], "not a firmware file name");
    uint8_t *data;
    size_t len;
    int e = vfs_load(path, FIRMWARE_MAX_FILE, OWNER_KERNEL, &data, &len);
    if (e) return refuse(p, a[2], a[3], why_of(e));
    const char *why = NULL;
    if (len > firmware_limit(name)) why = "the file is too large for this driver";
    else if (!consented(data, len, name)) why = "an administrator did not approve it";
    else {
        /* the approval is the right to keep this one file: /data is root's, and so is what lands there */
        uint16_t uid = current_task->uid;
        current_task->uid = 0;
        if ((e = firmware_save(name, data, len))) why = why_of(e);
        current_task->uid = uid;
    }
    kfree(data);
    if (why) return refuse(p, a[2], a[3], why);
    kprintf("[firmware] %s installed by uid %u\n", name, (unsigned)current_task->uid);
    return 0;
}

static long sys_firmware_remove(struct proc *p, const uint64_t *a)
{
    if (!p->is_system || p->helper || proc_confined(p)) return -C3_EACCES;
    char name[FIRMWARE_NAME_MAX] = "";
    long r = strncpy_from_user(p, name, a[0], sizeof(name));
    if (r < 0) return r;
    if (current_task->uid) return refuse(p, a[1], a[2], "only root removes firmware");
    int e = firmware_delete(name);
    return e ? refuse(p, a[1], a[2], why_of(e)) : 0;
}

SYSCALL(C3_firmware_install, PERM_SYSTEM, sys_firmware_install);
SYSCALL(C3_firmware_remove, PERM_SYSTEM, sys_firmware_remove);
