/* The system calls of drag and drop (include/win.h, "Drag and drop"; the rules are in gui/dnd.c). Everything a
 * process gives is copied in before the display server sees it, and what it gets is copied out after the server
 * has released its lock. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "win.h"

void *win_px_alloc(size_t bytes);           /* whole pages (proc/sys_c3.c) */
void  win_px_free(void *px, size_t bytes);

static long sys_win_drag_begin(struct proc *p, const uint64_t *a)
{
    int id = (int)a[0];
    if (!proc_owns_win(p, id)) return -C3_ENOENT;
    struct win_drag_desc d;
    if (copy_from_user(p, &d, a[1], sizeof(d))) return -C3_EFAULT;
    if (d.size != sizeof(d) || !d.data || !d.bytes || d.bytes > WIN_DRAG_DATA_MAX) return -C3_EINVAL;

    uint64_t udata = (uint64_t)(uintptr_t)d.data, ulabel = (uint64_t)(uintptr_t)d.label, uicon = (uint64_t)(uintptr_t)d.icon;
    size_t icon_bytes = WIN_DRAG_ICON_SIDE * WIN_DRAG_ICON_SIDE * 4;
    char label[WIN_DRAG_LABEL_MAX] = "";
    void *data = win_px_alloc(d.bytes);
    uint32_t *icon = d.icon ? kmalloc(icon_bytes) : NULL;
    long r = -C3_ENOMEM;
    if (data && (!uicon || icon)) {
        r = -C3_EFAULT;
        if (!copy_from_user(p, data, udata, d.bytes) && (!uicon || !copy_from_user(p, icon, uicon, icon_bytes)) &&
            (!ulabel || strncpy_from_user(p, label, ulabel, sizeof(label)) != -C3_EFAULT)) {     /* longer: cut */
            label[sizeof(label) - 1] = 0;
            d.data = data;
            d.label = label;
            d.icon = icon;
            r = win_drag_begin(id, &d) ? -C3_EPERM : 0;
        }
    }
    kfree(icon);
    if (data) win_px_free(data, d.bytes);
    return r;
}
SYSCALL(C3_win_drag_begin, PERM_NONE, sys_win_drag_begin);

static long sys_win_drag_answer(struct proc *p, const uint64_t *a)
{
    if (!proc_owns_win(p, (int)a[0])) return -C3_ENOENT;
    return win_drag_answer((int)a[0], (int)a[1], (int)a[2]) ? -C3_EINVAL : 0;
}
SYSCALL(C3_win_drag_answer, PERM_NONE, sys_win_drag_answer);

/* take and peek: into a buffer of the kernel, then out to the process. `refused` is the error for -1. */
static long read_items(struct proc *p, const uint64_t *a, int (*get)(uint32_t, void *, int), long refused)
{
    int max = (int)a[2] < 0 ? 0 : (int)a[2];
    if (max > (int)WIN_DRAG_DATA_MAX) max = WIN_DRAG_DATA_MAX;
    void *buf = max ? win_px_alloc((size_t)max) : NULL;
    if (max && !buf) return -C3_ENOMEM;
    int n = get((uint32_t)a[0], buf, max);
    long r = n < 0 ? refused : n;
    if (n >= 0 && n <= max && copy_to_user(p, a[1], buf, (size_t)n)) r = -C3_EFAULT;
    if (buf) win_px_free(buf, (size_t)max);
    return r;
}

static long sys_win_drag_take(struct proc *p, const uint64_t *a) { return read_items(p, a, win_drag_take, -C3_ENOENT); }
SYSCALL(C3_win_drag_take, PERM_NONE, sys_win_drag_take);

static long sys_win_drag_open(struct proc *p, const uint64_t *a)
{
    int r = win_drag_open((uint32_t)a[0], (int)a[1]);
    return r == -1 ? -C3_ENOENT : r;
}
SYSCALL(C3_win_drag_open, PERM_NONE, sys_win_drag_open);

static long sys_win_drag_peek(struct proc *p, const uint64_t *a) { return read_items(p, a, win_drag_peek, -C3_EPERM); }
SYSCALL(C3_win_drag_peek, PERM_NONE, sys_win_drag_peek);
