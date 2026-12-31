/* The system calls of "what plays" (include/media.h; the table is in gui/media.c). */
#include "kernel.h"
#include "proc.h"
#include "c3os.h"
#include "media.h"
#include "../gui/media_gui.h"
#include "../gui/media_core.h"

static long sys_media_publish(struct proc *p, const uint64_t *a)
{
    /* the entry is shown on the locked screen under no app name: only the system's own apps, told apart by
     * where they were loaded from, never by what they call themselves */
    if (!p->is_system) return -C3_EACCES;
    struct media_info *info = kmalloc(sizeof(*info));
    if (!info) return -C3_ENOMEM;
    long r = copy_from_user(p, info, a[0], sizeof(info->size));
    if (!r && info->size != sizeof(*info)) r = -C3_EINVAL;      /* a shorter one is not read past its end */
    if (!r) r = copy_from_user(p, info, a[0], sizeof(*info));
    if (r) r = r == -C3_EINVAL ? r : -C3_EFAULT;
    else {
        int got = media_publish_current(info);
        r = got == MEDIA_OK ? 0 : got == MEDIA_BUSY ? -C3_EBUSY : -C3_EINVAL;
    }
    kfree(info);
    return r;
}
SYSCALL(C3_media_publish, PERM_NONE, sys_media_publish);

static long sys_media_wait(struct proc *p, const uint64_t *a)
{
    uint32_t button;
    int got = media_wait_current(&button, (uint32_t)a[1]);
    if (got < 0) return -C3_ENOENT;
    if (got && copy_to_user(p, a[0], &button, sizeof(button))) return -C3_EFAULT;
    return got;
}
SYSCALL(C3_media_wait, PERM_NONE, sys_media_wait);
