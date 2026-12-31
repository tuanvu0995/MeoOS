/* The system calls of the Open and Save dialogs for sandboxed apps (include/filepick.h; the requests are in
 * gui/filepick.c). The app names no path and no folder, and gets none back. For Open the chooser, which the kernel
 * starts from the system image, hands over a file it has opened read-only. For Save it names the path the user
 * agreed to; the app writes a new file beside it, made here, which takes that name on commit. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "fdops.h"
#include "ksync.h"
#include "../gui/filepick_server.h"
#include "../gui/gui_session.h"
#include "pathbuf.h"
#include "perm.h"
#include "sandbox.h"
#include "utf8.h"
#include "vfs.h"

#define CHOOSER "filechooser"
#define SAVES   8       /* new files that wait for a commit, over all processes */
#define SUGGEST_MAX 128 /* bytes of a name an app may suggest, so that its ending stays in sight */

/* One new file that the app of process (pid, serial) is writing */
struct save {
    int      pid;           /* the process; 0: free */
    uint64_t ino;           /* of the new file: what a descriptor is matched by */
    bool     replace;       /* the user was asked about the file that is at the name */
    uint16_t mode;          /* given to the file when it takes the name; until then only its owner may read it */
    char    *path, *temp;   /* the name agreed to and the new file (kmalloc) */
};
static struct save saves[SAVES];
static struct rmutex saves_lock = RMUTEX_INIT;

static const struct task *me(void) { return current_task->app ? &tasks[current_task->app] : current_task; }

/* Endings as the chooser takes them: "" or 1 to 8 letters and digits each, separated by commas */
static bool endings_ok(const char *e)
{
    if (!*e) return true;
    for (int n = 0;; e++) {
        if (*e == ',' || !*e) {
            if (!n || n > 8) return false;
            if (!*e) return true;
            n = 0;
        } else if ((*e >= 'a' && *e <= 'z') || (*e >= 'A' && *e <= 'Z') || (*e >= '0' && *e <= '9')) n++;
        else return false;
    }
}

/* Characters that do not show, or that change how the text around them is read */
static bool hidden_char(uint32_t c)
{
    return c < 0x20 || (c >= 0x7F && c <= 0xA0) || c == 0xAD || c == 0x61C || c == 0x180E ||
           (c >= 0x2000 && c <= 0x200F) || (c >= 0x2028 && c <= 0x202F) || (c >= 0x205F && c <= 0x206F) ||
           c == 0x3000 || c == 0xFEFF;
}

/* A name an app may suggest in the Save dialog: one for a new entry of a folder that reads as what it is. UTF-8 of
 * at most SUGGEST_MAX bytes, no "/", "..", leading dot, hidden or text direction characters, and no run of spaces
 * that would push the ending out of sight. The user may still type such a name. */
static bool name_ok(const char *n)
{
    size_t len = 0;
    while (len < C3_FILE_PICK_NAME && n[len]) len++;
    if (!len || len > SUGGEST_MAX || n[0] == '.') return false;
    uint32_t last = 0, c = 0;
    for (size_t i = 0; i < len; last = c) {
        int k = utf8_decode(n + i, (int)(len - i), &c);
        if (k <= 0 || c == '/' || hidden_char(c) || (last == c && (c == ' ' || c == '.'))) return false;
        i += (size_t)k;
    }
    return true;
}

static long sys_file_pick(struct proc *p, const uint64_t *a)
{
    int win = (int)a[0];
    if (!proc_owns_win(p, win)) return -C3_ENOENT;
    if (!a[1]) {
        filepick_cancel(win, (int)a[2]);
        return 0;
    }
    struct c3_file_pick pick;
    if (copy_from_user(p, &pick, a[1], sizeof(pick))) return -C3_EFAULT;
    if (pick.size != sizeof(pick) || pick.kind > C3_PICK_SAVE || pick.endings[C3_FILE_PICK_ENDINGS - 1] ||
        !endings_ok(pick.endings) || (pick.kind != C3_PICK_ALL && pick.endings[0]) ||
        (pick.kind == C3_PICK_SAVE ? !name_ok(pick.name) : pick.name[0] != 0))
        return -C3_EINVAL;
    if (p->restrict_level || p->deny || p->helper || p->outside_loader || !p->app_id[0]) return -C3_EPERM;

    struct filepick_req req = { .win = win, .uid = (int)current_task->uid, .kind = pick.kind };
    memcpy(req.endings, pick.endings, sizeof(req.endings));
    memcpy(req.name, pick.name, sizeof(req.name));
    proc_app_label(p->app_id, req.app);
    for (char *c = req.app; *c; c++)
        if ((unsigned char)*c < 0x20) *c = ' ';

    task_nokill_enter();                        /* a request that is kept gets its chooser or is taken back */
    long r = filepick_begin(&req);
    if (r > 0) {
        uint32_t serial = 0;
        int pid = session_spawn(CHOOSER " pick", CHOOSER, true, &serial);
        filepick_started((int)r, pid, serial);
        if (pid <= 0) r = -C3_EAGAIN;
    }
    task_nokill_leave();
    return r;
}
SYSCALL(C3_file_pick, PERM_NONE, sys_file_pick);

/* ---- the new file of a Save ---- */
static void save_forget(struct save *s)
{
    kfree(s->path);
    kfree(s->temp);
    *s = (struct save){ 0 };
}

/* Is the file at the new file's name still the one that was made? Another save may use the name later */
static bool temp_ours(const struct save *s)
{
    struct vstat st;
    uint64_t ino = 0;
    return !vfs_stat_ino(s->temp, &st, &ino) && ino == s->ino;
}

/* Give a save up: its new file is removed */
static void save_drop(struct save *s)
{
    if (temp_ours(s)) vfs_remove(s->temp);
    save_forget(s);
}

/* The process's new file that `fd` is open on, or NULL. Call with saves_lock held */
static struct save *save_of(struct proc *p, int fd)
{
    const struct pfd *f = proc_fd(p, fd);
    uint64_t ino = 0;
    if (!f || !(f->flags & PFD_GIVEN) || proc_fd_ino(f, &ino)) return NULL;
    for (struct save *s = saves; s < saves + SAVES; s++)
        if (s->pid == p->pid && s->ino == ino) return s;
    return NULL;
}

/* Make the new file beside `path` and give it to the process: a descriptor, or -errno. The old file, if the user
 * was asked about one, is not touched; its owner goes to the new one now, its mode on commit. Takes `path` over on success. */
static long save_start(struct proc *p, char *path, bool replace)
{
    const char *base = strrchr(path, '/') + 1;
    struct vstat old;
    bool there = !vfs_stat(path, &old);
    if (there && !replace) return -C3_EEXIST;
    if (there && old.type != VT_FILE) return -C3_EACCES;
    if (there) {                                /* a file that may not be written is not replaced either */
        int k = vfs_open(path, VO_WRITE);
        if (k < 0) return k;
        vfs_close(k);
    }
    struct save *s = NULL;
    for (struct save *t = saves; t < saves + SAVES && !s; t++)
        if (!t->pid) s = t;
    if (!s) return -C3_EMFILE;
    /* the kernel's own memory, here and for `path`: what a task allocates goes away with it */
    char *temp = kmalloc_owner(VPATH_MAX, OWNER_KERNEL);
    if (!temp) return -C3_ENOMEM;
    int k = -C3_EEXIST;
    for (int n = 0; k == -C3_EEXIST && n < 100; n++) {
        /* "<folder>/.<name>.<n>.part"; a long name is cut so that the whole stays a name */
        size_t dir = (size_t)(base - path), len = strlen(base);
        if (len > 200) len = 200;
        if (dir + len + 16 > VPATH_MAX) { k = -C3_ENAMETOOLONG; break; }
        memcpy(temp, path, dir);
        temp[dir] = '.';
        memcpy(temp + dir + 1, base, len);
        ksnprintf(temp + dir + 1 + len, 16, ".%d.part", n);
        k = vfs_create(temp, VO_READ | VO_WRITE | VO_CREAT | VO_EXCL, 0600);
    }
    struct vstat st;
    uint64_t ino = 0;
    long r = k < 0 ? k : 0;
    uint16_t mode = there ? old.mode & 01777 : 0644;    /* a new one: as open() makes it, less the umask */
    if (!r && there && vfs_fset_owner(k, old.uid, old.gid)) {
        /* a group that cannot be given: the own group gets nothing instead. Another owner: refused */
        if (old.uid == current_task->uid) mode &= 01707;
        else r = -C3_EACCES;
    }
    if (!r) r = vfs_fstat_ino(k, &st, &ino);
    if (r) {
        if (k >= 0) {
            vfs_close(k);
            vfs_remove(temp);
        }
        kfree(temp);
        return r;
    }
    long fd = proc_fd_install_given(p, k);      /* closes it when it fails */
    if (fd < 0) {
        vfs_remove(temp);
        kfree(temp);
        return fd;
    }
    *s = (struct save){ .pid = p->pid, .ino = ino, .replace = replace, .mode = mode,
                        .path = path, .temp = temp };
    return fd;
}

/* The new file takes the chosen name. `*named`: it did, whatever is returned. Call with saves_lock held */
static long save_commit(struct proc *p, const struct save *s, const struct pfd *f, bool *named)
{
    /* on stable storage before it takes the name: a stop between the two leaves the old file */
    proc_writeback_all(s->ino);
    long r = temp_ours(s) ? 0 : -C3_ENOENT;
    if (!r && !p->is_system && perm_drop_closed(p, s->path)) r = -C3_EACCES;
    if (r) return r;
    r = proc_fd_chmod(f, s->mode);
    if (!r) r = proc_fd_sync(f);
    if (!r) r = vfs_rename2(s->temp, s->path, s->replace ? 0 : VR_NOREPLACE);
    if (r) {
        proc_fd_chmod(f, 0600);
        return r;
    }
    *named = true;
    return proc_fd_sync(f);                             /* SenFS commits the new name too */
}

static long sys_file_pick_commit(struct proc *p, const uint64_t *a)
{
    int fd = (int)a[0];
    task_nokill_enter();
    rmutex_lock(&saves_lock);
    struct save *s = save_of(p, fd);
    long r = s ? 0 : -C3_EBADF;
    if (s) {
        bool over = !a[1];                              /* a discard ends the save */
        if (a[1]) r = save_commit(p, s, proc_fd(p, fd), &over);
        if (over) {
            if (a[1]) save_forget(s);
            else save_drop(s);
            proc_fd_close(p, fd);
        }
    }
    rmutex_unlock(&saves_lock);
    task_nokill_leave();
    return r;
}
SYSCALL(C3_file_pick_commit, PERM_NONE, sys_file_pick_commit);

/* The process closed the last descriptor of a file it was given: a save that waits for it cannot be committed any
 * more, so its new file is removed and its place is free */
void filepick_fd_closed(struct proc *p, const struct pfd *f)
{
    uint64_t ino = 0;
    if (proc_fd_ino(f, &ino)) return;
    rmutex_lock(&saves_lock);
    for (struct save *s = saves; s < saves + SAVES; s++)
        if (s->pid == p->pid && s->ino == ino) save_drop(s);
    rmutex_unlock(&saves_lock);
}

/* A process ends: what it did not commit is removed */
void filepick_proc_exit(struct proc *p)
{
    int pid = p->pid;
    rmutex_lock(&saves_lock);
    for (struct save *s = saves; s < saves + SAVES; s++)
        if (s->pid == pid) save_drop(s);
    rmutex_unlock(&saves_lock);
}

static long sys_file_pick_take(struct proc *p, const uint64_t *a)
{
    int win = (int)a[0];
    uint32_t size;
    if (copy_from_user(p, &size, a[1], sizeof(size))) return -C3_EFAULT;
    if (size != sizeof(struct c3_file_picked)) return -C3_EINVAL;
    if (!proc_owns_win(p, win)) return -C3_ENOENT;

    struct c3_file_picked out = { .size = size, .fd = -1 };
    struct filepick_answer got = { 0 };
    PATH_BUF(path);
    if (!path) return -C3_ENOMEM;
    task_nokill_enter();                        /* the file is this task's until it is the process's */
    long r = filepick_take(win, &got);
    if (!r) {
        /* the places a dropped file may not come from are not picked either; asked for the app, as it is now */
        if (got.path) strlcpy(path, got.path, VPATH_MAX);
        else if (proc_fd_file_path(&got.file, path)) r = -C3_ENOENT;
        if (!r && !p->is_system && perm_drop_closed(p, path)) r = -C3_EACCES;
        const char *base = r ? NULL : strrchr(path, '/');
        if (base) strlcpy(out.name, base + 1, sizeof(out.name));
        long fd = r;
        if (!r && got.path) {
            rmutex_lock(&saves_lock);
            fd = save_start(p, got.path, got.replace);
            rmutex_unlock(&saves_lock);
            if (fd >= 0) got.path = NULL;       /* the list of saves has it */
        } else if (!r) {
            proc_fd_rewind(&got.file);
            fd = proc_fd_receive(p, &got.file, true);       /* drops the reference when it fails */
            got.file.ops = NULL;
            if (fd >= 0) proc_slot(p, (int)fd)->flags |= PFD_GIVEN;    /* a gift to read: nothing of it changes */
        }
        if (fd < 0) r = fd;
        else out.fd = (int32_t)fd;
        if (got.file.ops && got.file.ops->close) got.file.ops->close(got.file.obj);
        kfree(got.path);
    }
    task_nokill_leave();
    if (!r && copy_to_user(p, a[1], &out, sizeof(out))) {
        proc_fd_close(p, out.fd);
        r = -C3_EFAULT;
    }
    return r;
}
SYSCALL(C3_file_pick_take, PERM_NONE, sys_file_pick_take);

/* A full path in the plain form: no empty, "." or ".." part, so that it names what it says */
static bool path_plain(const char *path)
{
    if (path[0] != '/') return false;
    for (const char *part = path + 1;; ) {
        size_t n = strcspn(part, "/");
        if (!n || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.')) return false;
        if (!part[n]) return true;
        part += n + 1;
    }
}

/* ---- the chooser's: a system program that the request was recorded for (gui/filepick.c checks which) ---- */
static long sys_file_pick_info(struct proc *p, const uint64_t *a)
{
    struct c3_file_pick_info info;
    if (copy_from_user(p, &info.size, a[0], sizeof(info.size))) return -C3_EFAULT;
    if (info.size != sizeof(info)) return -C3_EINVAL;
    if (!p->is_system) return -C3_EPERM;
    int r = filepick_info((int)(me() - tasks), me()->serial, &info);
    if (r) return r;
    return copy_to_user(p, a[0], &info, sizeof(info)) ? -C3_EFAULT : 0;
}
SYSCALL(C3_file_pick_info, PERM_NONE, sys_file_pick_info);

static long sys_file_pick_attach(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EPERM;
    return filepick_attach((int)(me() - tasks), me()->serial, (int)a[0]);
}
SYSCALL(C3_file_pick_attach, PERM_NONE, sys_file_pick_attach);

static long sys_file_pick_answer(struct proc *p, const uint64_t *a)
{
    if (!p->is_system) return -C3_EPERM;
    int pid = (int)(me() - tasks), fd = (int)a[0];
    if (fd == -1 && a[1]) {
        PATH_BUF(path);
        if (!path) return -C3_ENOMEM;
        long n = strncpy_from_user(p, path, a[1], VPATH_MAX);
        if (n < 0) return n;
        if (!path_plain(path)) return -C3_EINVAL;
        struct filepick_answer answer = { .replace = a[2] != 0 };
        answer.path = kmalloc_owner(strlen(path) + 1, OWNER_KERNEL);    /* it outlives the chooser */
        if (!answer.path) return -C3_ENOMEM;
        strcpy(answer.path, path);
        task_nokill_enter();
        int r = filepick_answer(pid, me()->serial, &answer);
        if (r) kfree(answer.path);
        task_nokill_leave();
        return r;
    }
    if (fd == -1) return filepick_answer(pid, me()->serial, NULL);
    const struct pfd *f = proc_fd(p, fd);
    if (!f) return -C3_EBADF;
    if (!proc_fd_plain_readonly(f) || !f->ops->ref) return -C3_EACCES;     /* a regular file, opened to read */
    struct filepick_answer answer = { .file = *f };
    struct pfd *file = &answer.file;
    task_nokill_enter();                        /* from the reference to the server holding it */
    long r = file->ops->ref(file->obj) ? 0 : -C3_EMFILE;
    if (!r) {
        r = filepick_answer(pid, me()->serial, &answer);
        if (r && file->ops->close) file->ops->close(file->obj);
    }
    task_nokill_leave();
    return r;
}
SYSCALL(C3_file_pick_answer, PERM_NONE, sys_file_pick_answer);
