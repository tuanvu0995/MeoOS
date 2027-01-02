/* The system calls of hand-off (include/handoff.h, docs/apps/handoff.md; the sheet and the pending items are in
 * gui/handoff.c). Everything a process gives is checked and copied here, and what it takes is copied out after the
 * display server has let go of it. Which apps take a type is read from what was signed: the table of the system
 * image and the file app.handoff of an installed package. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "../gui/discovered.h"
#include "../gui/handoff_match.h"
#include "../gui/handoff_server.h"
#include "pathbuf.h"
#include "pkg.h"
#include "sandbox.h"

void *win_px_alloc(size_t bytes);           /* whole pages (proc/sys_c3.c) */

#define ACCEPT_FILE     "app.handoff"       /* tools/c3pkg.py */
#define ACCEPT_BYTES    2560                /* 32 entries of the longest type */

/* Who may take part: not a restricted, masked or helper process, and only a program that is what its id says */
static bool may_take_part(const struct proc *p)
{
    return !p->restrict_level && !p->deny && !p->helper && !p->outside_loader && p->app_id[0];
}

/* The name the user knows the app by */
void proc_app_label(const char *id, char name[32])
{
    const struct discovered_app *d = discovered_find(id);
    const char *system = d ? d->label : pkg_system_app_name(id);
    struct pkg_info info;
    if (system) strlcpy(name, system, 32);
    else if (!pkg_info(id, &info) && info.name[0]) strlcpy(name, info.name, 32);
    else strlcpy(name, id, 32);
}

static int add(struct handoff_name *to, int n, const char *id, const char *name)
{
    if (n < HANDOFF_CHOICES) {
        strlcpy(to[n].id, id, sizeof(to[n].id));
        strlcpy(to[n].name, name, sizeof(to[n].name));
        n++;
    }
    return n;
}

/* The apps that take verb and type, or only `target` if it does; at most HANDOFF_CHOICES */
static int handlers(uint32_t verb, const char *type, const char *target, struct handoff_name *to)
{
    int n = 0;
    for (int i = 0; i < discovered_app_count; i++) {
        const struct discovered_app *d = &discovered_apps[i];
        if ((!target || !strcmp(target, d->cmd)) && handoff_accepts(d->accepts, verb, type)) n = add(to, n, d->cmd, d->label);
    }
    char *list = kmalloc(ACCEPT_BYTES + 1);
    PATH_BUF(path);
    struct pkg_info info;
    for (int i = 0; list && path && !pkg_list(i, &info); i++) {
        if (target && strcmp(target, info.id)) continue;
        ksnprintf(path, VPATH_MAX, "%s/%s/%s", SBX_APP_ROOT, info.id, ACCEPT_FILE);
        int len = file_read(path, list, ACCEPT_BYTES);
        if (len <= 0) continue;
        list[len] = 0;
        if (handoff_accepts(list, verb, type)) n = add(to, n, info.id, info.name);
    }
    kfree(list);
    return n;
}

static long send(struct proc *p, const struct c3_handoff *h, struct handoff_item *it, const char *target)
{
    const struct pfd *f = NULL;
    if (!h->data) {
        f = proc_fd(p, h->fd);
        if (!f) return -C3_EBADF;
        if (!proc_fd_plain_readonly(f) || !f->ops->ref) return -C3_EACCES;
    }
    if (!may_take_part(p) || !win_handoff_gesture()) return -C3_EPERM;

    struct handoff_name to[HANDOFF_CHOICES], source;
    int n = handlers(it->verb, it->type, target, to);
    if (!n) return -C3_ENOENT;
    strlcpy(source.id, p->app_id, sizeof(source.id));
    proc_app_label(p->app_id, source.name);

    if (h->data) {
        it->bytes = h->bytes;
        it->data = win_px_alloc(h->bytes);
        if (!it->data) return -C3_ENOMEM;
        if (copy_from_user(p, it->data, (uint64_t)(uintptr_t)h->data, h->bytes)) {
            handoff_item_release(it);
            return -C3_EFAULT;
        }
    }
    /* from the reference to the server holding it, nothing may end this task */
    task_nokill_enter();
    long r = 0;
    if (f) {
        if (!f->ops->ref(f->obj)) r = -C3_EMFILE;
        else it->file = *f;
    }
    if (!r) r = win_handoff_post(it, &source, to, n, !p->is_system || n > 1);
    if (r) handoff_item_release(it);
    task_nokill_leave();
    return r;
}

static long sys_handoff(struct proc *p, const uint64_t *a)
{
    struct c3_handoff h;
    if (copy_from_user(p, &h, a[0], sizeof(h))) return -C3_EFAULT;
    if (h.size != sizeof(h) || (h.verb != C3_HANDOFF_OPEN && h.verb != C3_HANDOFF_ADD)) return -C3_EINVAL;
    if (h.data ? !h.bytes || h.fd != -1 : h.bytes || h.fd < 0) return -C3_EINVAL;
    if (h.bytes > C3_HANDOFF_DATA_MAX) return -C3_E2BIG;

    struct handoff_item it = { .verb = h.verb, .uid = (int)current_task->uid };
    strlcpy(it.source, p->app_id, sizeof(it.source));
    long len = strncpy_from_user(p, it.type, (uint64_t)(uintptr_t)h.type, sizeof(it.type));
    if (len == -C3_EFAULT) return len;
    if (len < 0 || len >= (long)sizeof(it.type) || !handoff_type_ok(it.type)) return -C3_EINVAL;
    char target[C3_HANDOFF_APP_MAX] = "";
    if (h.target) {
        len = strncpy_from_user(p, target, (uint64_t)(uintptr_t)h.target, sizeof(target));
        if (len == -C3_EFAULT) return len;
        if (len < 0 || len >= (long)sizeof(target) || !sbx_id_ok(target)) return -C3_EINVAL;
    }
    return send(p, &h, &it, h.target ? target : NULL);
}
SYSCALL(C3_handoff, PERM_NONE, sys_handoff);

static long sys_handoff_take(struct proc *p, const uint64_t *a)
{
    uint32_t size;
    if (copy_from_user(p, &size, a[0], sizeof(size))) return -C3_EFAULT;
    if (size != sizeof(struct c3_handoff_item)) return -C3_EINVAL;
    if (!may_take_part(p)) return -C3_EPERM;
    uint32_t max = a[2] > C3_HANDOFF_DATA_MAX ? C3_HANDOFF_DATA_MAX : (uint32_t)a[2];

    task_nokill_enter();                            /* the item is this task's until it is the process's */
    struct handoff_item it;
    long r = win_handoff_take(p->app_id, (int)current_task->uid, max, &it);
    if (r && r != -C3_ERANGE) {
        task_nokill_leave();
        return r;
    }
    struct c3_handoff_item out = { .size = size, .verb = it.verb, .bytes = it.data || r ? it.bytes : 0, .fd = -1 };
    memcpy(out.type, it.type, sizeof(out.type));
    memcpy(out.source, it.source, sizeof(out.source));
    if (!r && it.data && copy_to_user(p, a[1], it.data, it.bytes)) r = -C3_EFAULT;
    if (!r && it.file.ops) {
        proc_fd_rewind(&it.file);
        if (!it.file.ops->ref(it.file.obj)) r = -C3_EMFILE;     /* one kept, to put back if the rest fails */
        else {
            out.fd = proc_fd_receive(p, &it.file, true);
            if (out.fd < 0) r = out.fd;
        }
    }
    if ((!r || r == -C3_ERANGE) && copy_to_user(p, a[0], &out, sizeof(out))) {
        if (out.fd >= 0) proc_fd_close(p, out.fd);
        r = -C3_EFAULT;
    }
    if (r != -C3_ERANGE) {
        if (r) win_handoff_put_back(p->app_id, &it);
        else handoff_item_release(&it);
    }
    task_nokill_leave();
    return r;
}
SYSCALL(C3_handoff_take, PERM_NONE, sys_handoff_take);
