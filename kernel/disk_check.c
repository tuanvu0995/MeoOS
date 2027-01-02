/* Check a mounted volume in the background (docs/system/disks-design.md 4.4): one at a time, in a task of its own that
 * takes the file system lock for a few blocks at a time. It only reads. */
#include "kernel.h"
#include "ksync.h"
#include "disk_service.h"
#include "vfs.h"

#define STEP_BLOCKS     64u                 /* 256 KiB read under one hold of the lock */
#define PAUSE_MS        2u                  /* lets waiting file calls run */
#define NOMEM_TRIES     500u

static struct c3_disk_check check;          /* under lock */
static volatile bool cancel;
static struct rmutex lock = RMUTEX_INIT;

static void check_task(void *arg)
{
    (void)arg;
    uint8_t state = C3_CHECK_CANCELLED;
    int error = 0;
    for (unsigned nomem = 0; !cancel; task_sleep(PAUSE_MS)) {
        bool done = false;
        struct vfs_scrub_stats s = { 0 };
        int r = vfs_scrub_step(STEP_BLOCKS, &done, &s);
        if (r == VE_NOENT) break;           /* unmounted */
        if (r == VE_NOMEM && ++nomem < NOMEM_TRIES) continue;
        rmutex_lock(&lock);
        check.nodes = s.nodes;
        check.blocks = s.blocks;
        check.bad_nodes = s.bad_nodes;
        check.bad_blocks = s.bad_blocks;
        rmutex_unlock(&lock);
        if (r || done) {
            state = r ? C3_CHECK_FAILED : C3_CHECK_DONE;
            error = r;
            break;
        }
    }
    vfs_scrub_end();
    rmutex_lock(&lock);
    check.error = error;
    check.state = state;
    rmutex_unlock(&lock);
}

int disk_check_start(const char *at)
{
    rmutex_lock(&lock);
    int r = check.state == C3_CHECK_RUNNING ? VE_BUSY : vfs_scrub_start(at);
    if (!r) {
        check = (struct c3_disk_check){ .state = C3_CHECK_RUNNING };
        strlcpy(check.at, at, sizeof(check.at));
        cancel = false;
        if (task_create("disk-check", check_task, NULL, 16384, 1, current_task->tty) < 0) {
            vfs_scrub_end();
            check.state = 0;
            r = VE_NOMEM;
        }
    }
    rmutex_unlock(&lock);
    return r;
}

int disk_check_state(struct c3_disk_check *out)
{
    rmutex_lock(&lock);
    *out = check;
    rmutex_unlock(&lock);
    return out->state ? 0 : VE_NOENT;
}

int disk_check_cancel(void)
{
    cancel = true;
    return 0;
}
