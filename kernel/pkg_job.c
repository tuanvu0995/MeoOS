/* The background installation (PKG_F_BACKGROUND): a large package takes long, and the process that asked has a
 * window to keep drawing. pkg_start() runs the same installer in a kernel task, pkg_progress() tells how far it is.
 * There is one job at a time; its result stays until the next one starts. The task cannot be killed, so a job that
 * is running always ends with a result. */
#include "kernel.h"
#include "vfs.h"
#include "shell.h"
#include "appicon.h"
#include "pkg_internal.h"

#define JOB_STACK 16384                 /* bytes, as the "pkg" command has */

/* state, uid and the start of a job change with interrupts masked; while it runs only its task writes the rest */
static struct {
    struct pkg_progress p;
    uint16_t uid;                       /* who started it: only that user and root see it */
    unsigned flags;
    struct pkg_consent consent;         /* taken in the task that asked: an approval belongs to it */
    char path[VPATH_MAX];
    uint8_t icon[APPICON_BYTES];
} job;

static void job_task(void *arg)
{
    (void)arg;
    struct pkg_info info;
    memset(&info, 0, sizeof(info));
    int err = pkg_install_run(job.path, job.flags, &info, job.icon, &job.p, &job.consent);
    irq_state_t f = arch_irq_save();
    if (info.id[0]) job.p.info = info;
    job.p.err = err;
    job.p.state = PKG_JOB_DONE;
    arch_irq_restore(f);
}

int pkg_start(const char *path, unsigned flags)
{
    if (strlen(path) >= sizeof(job.path)) return PKG_E_IO;
    struct pkg_consent consent = { .program = pkg_asked_by_program() };
    if (!(flags & PKG_F_VERIFY_ONLY)) pkg_take_consent(path, &consent);
    task_make_room();                   /* now: task_create() does not collect with interrupts masked */
    irq_state_t f = arch_irq_save();    /* the task must not run before the job is set up */
    int r = PKG_E_BUSY;
    if (job.p.state != PKG_JOB_RUNNING) {
        int pid = task_create("pkg-install", job_task, NULL, JOB_STACK, 2, current_task->tty);
        r = pid < 0 ? PKG_E_NOMEM : PKG_OK;
        if (!r) {
            tasks[pid].nokill = 1;
            memset(&job.p, 0, sizeof(job.p));
            job.p.state = PKG_JOB_RUNNING;
            job.uid = current_task->uid;
            job.flags = flags;
            job.consent = consent;
            strlcpy(job.path, path, sizeof(job.path));
        }
    }
    arch_irq_restore(f);
    return r;
}

void pkg_progress(struct pkg_progress *out, uint8_t *icon)
{
    memset(out, 0, sizeof(*out));
    irq_state_t f = arch_irq_save();
    bool mine = !current_task->uid || current_task->uid == job.uid;
    if (mine) *out = job.p;
    arch_irq_restore(f);
    /* a finished job's icon no longer changes until the next one starts */
    if (icon && out->state == PKG_JOB_DONE && out->info.icon) memcpy(icon, job.icon, APPICON_BYTES);
}
