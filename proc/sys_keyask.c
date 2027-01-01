/* System calls of web passwords through KeyApp (include/keyapp.h; the request is kept in gui/keyask.c). An app
 * names an origin, an account and, to save, a password. Who the app is comes from the loader's record, never
 * from the call. The secrets pass through the kernel and are wiped there. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "../gui/keyask_server.h"
#include "../gui/gui_session.h"
#include "kernel.h"
#include "monocypher.h"         /* crypto_wipe */
#include "pathbuf.h"
#include "pkg.h"

#define AGENT "keyapp"

static const struct task *me(void) { return current_task->app ? &tasks[current_task->app] : current_task; }

static bool is_keyapp(const struct proc *p) { return p->is_system && !strcmp(p->app_id, KEYAPP_ID); }

/* The main program of an installed package that the vendor signed: not a helper (a browser's web processes are),
 * not a process that gave rights up, not one started through a loader from outside */
static bool may_ask(const struct proc *p)
{
    PATH_BUF(main);
    if (!main || p->is_system || p->restrict_level || p->deny || p->helper || p->outside_loader) return false;
    ksnprintf(main, VPATH_MAX, "/data/apps/%s/app.elf", p->app_id);
    return !strcmp(p->exe, main) && pkg_signer_is_vendor(p->app_id);
}

static long sys_keyapp_ask(struct proc *p, const uint64_t *a)
{
    int win = (int)a[0];
    if (!proc_owns_win(p, win)) return -C3_ENOENT;
    if (!a[1]) {
        keyask_cancel(win, (int)a[2]);
        return 0;
    }
    if (!may_ask(p)) return -C3_EPERM;

    struct c3_keyapp_request *req = kmalloc(sizeof(*req));
    if (!req) return -C3_ENOMEM;
    memset(req, 0, sizeof(*req));
    task_nokill_enter();                        /* a kill waits: the copy of the password is wiped first */
    long r = copy_from_user(p, &req->ask, a[1], sizeof(req->ask)) ? -C3_EFAULT : 0;
    if (!r && !keyapp_ask_valid(&req->ask)) r = -C3_EINVAL;
    int uid = (int)current_task->uid;
    if (!r) {
        req->kind = req->ask.kind;
        strlcpy(req->app_id, p->app_id, sizeof(req->app_id));
        proc_app_label(p->app_id, req->app_name);
        for (char *c = req->app_name; *c; c++)
            if ((unsigned char)*c < 0x20) *c = ' ';
        r = keyask_begin(win, p->pid, uid, req);
    }
    crypto_wipe(req, sizeof(*req));
    kfree(req);
    if (r > 0 && keyask_wants_agent(uid)) {
        uint32_t serial = 0;
        int pid = session_spawn(AGENT " ask", AGENT, true, &serial);
        keyask_agent_started(uid, pid, serial);
        if (pid <= 0) r = -C3_EAGAIN;
    }
    task_nokill_leave();
    return r;
}
SYSCALL(C3_keyapp_ask, PERM_NONE, sys_keyapp_ask);

static long sys_keyapp_take(struct proc *p, const uint64_t *a)
{
    int win = (int)a[0];
    uint32_t size;
    struct c3_keyapp_result out;
    if (copy_from_user(p, &size, a[1], sizeof(size))) return -C3_EFAULT;
    if (size != sizeof(out)) return -C3_EINVAL;
    if (!proc_owns_win(p, win)) return -C3_ENOENT;
    task_nokill_enter();
    long r = keyask_take(win, p->pid, &out);
    if (!r && copy_to_user(p, a[1], &out, sizeof(out))) r = -C3_EFAULT;
    crypto_wipe(&out, sizeof(out));
    task_nokill_leave();
    return r;
}
SYSCALL(C3_keyapp_take, PERM_NONE, sys_keyapp_take);

static long agent_request(struct proc *p, uint64_t user, uint32_t timeout_ms)
{
    struct c3_keyapp_request *req = kmalloc(sizeof(*req));
    if (!req) return -C3_ENOMEM;
    long r = keyask_agent_request((int)(me() - tasks), me()->serial, req, timeout_ms > 5000 ? 5000 : timeout_ms);
    if (r == 1 && copy_to_user(p, user, req, sizeof(*req))) r = -C3_EFAULT;
    crypto_wipe(req, sizeof(*req));
    kfree(req);
    return r;
}

static long sys_keyapp_agent(struct proc *p, const uint64_t *a)
{
    int pid = (int)(me() - tasks);
    struct c3_keyapp_result result;
    if (!is_keyapp(p)) return -C3_EACCES;
    long r = -C3_EINVAL;
    task_nokill_enter();
    if (a[0] == KEYAPP_AGENT_REQUEST) r = agent_request(p, a[1], (uint32_t)a[2]);
    else if (a[0] == KEYAPP_AGENT_ATTACH) r = keyask_agent_attach(pid, me()->serial, (int)a[1]);
    else if (a[0] == KEYAPP_AGENT_PENDING) r = keyask_agent_pending(pid, me()->serial, (uint32_t)a[1]);
    else if (a[0] == KEYAPP_AGENT_ANSWER) {
        if (copy_from_user(p, &result, a[2], sizeof(result))) r = -C3_EFAULT;
        else if (result.size == sizeof(result)) {
            result.account[sizeof(result.account) - 1] = 0;
            result.secret[sizeof(result.secret) - 1] = 0;
            r = keyask_agent_answer(pid, me()->serial, (uint32_t)a[1], &result);
        }
        crypto_wipe(&result, sizeof(result));
    }
    task_nokill_leave();
    return r;
}
SYSCALL(C3_keyapp_agent, PERM_NONE, sys_keyapp_agent);

static long sys_keyapp_ctl(struct proc *p, const uint64_t *a)
{
    if (!is_keyapp(p)) return -C3_EACCES;
    int pid = (int)(me() - tasks);
    switch (a[0]) {
    case KEYAPP_CTL_LOCK:   return keyask_lock(pid, me()->serial);
    case KEYAPP_CTL_UNLOCK: keyask_unlock(pid, me()->serial); return 0;
    case KEYAPP_CTL_FORGET: keyask_forget((int)current_task->uid); return 0;
    default:                return -C3_EINVAL;
    }
}
SYSCALL(C3_keyapp_ctl, PERM_NONE, sys_keyapp_ctl);
