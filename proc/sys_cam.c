/* The camera as seen by processes (include/camera.h, docs/apps/camera-design.md): C3_cam_list, C3_cam_open and the
 * requests on the descriptor. The work is the camera core's (kernel/camera.c); here are the copies from and to
 * user memory, the wait for a frame and the mapping of the frame buffers, read-only, into the owner.
 *
 * The descriptor has no .ref: it stays in the process that opened it, so what is mapped is its owner's. */
#include "proc.h"
#include "poll.h"
#include "signal.h"
#include "camera.h"
#include "c3os_syscall.h"

struct cam_file {
    struct camera_handle *cam;
    struct rmutex lock;             /* start and stop of several threads, and the three fields below */
    struct camera_buffers *bufs;    /* one reference; NULL: nothing is mapped */
    uint64_t at, len;               /* where the three buffers are */
};

/* ---- the mapping ---- */

static void *buf_page(void *obj, uint64_t off)
{
    void *page = camera_buffers_page(obj, off);
    return page && page_ref(page) ? page : NULL;
}
static void buf_ref(void *obj) { camera_buffers_get(obj); }
static void buf_unref(void *obj) { camera_buffers_put(obj); }
static const struct vma_ops buf_ops = { .page = buf_page, .ref = buf_ref, .unref = buf_unref };

/* cam_file lock held. Takes a reference of its own on b for the range. The address, or -errno. */
static long map(struct proc *p, struct camera_buffers *b, uint64_t len)
{
    uint32_t pages = (uint32_t)(len / PAGE_SIZE);
    bool locked = proc_mm_lock(p);
    long at = p->mem->mem_max && p->mem->mm.pages + pages > p->mem->mem_max ? -C3_ENOMEM : (long)proc_mmap_find(p, len);
    if (!at) at = -C3_ENOMEM;
    if (at > 0 && !vma_add_object(p, (uint64_t)at, (uint64_t)at + len, MM_R | MM_NOWRITE, &buf_ops, b, 0))
        at = -C3_ENOMEM;
    else if (at > 0) {
        camera_buffers_get(b);
        for (uint64_t o = 0; o < len; o += PAGE_SIZE) {
            void *page = buf_page(b, o);
            if (!page || mm_map(&p->mem->mm, (uint64_t)at + o, page, MM_R | MM_SHARED)) {
                if (page) page_free(page);
                vma_remove(p, (uint64_t)at, (uint64_t)at + len);
                at = -C3_ENOMEM;
                break;
            }
        }
    }
    proc_mm_unlock(p, locked);
    return at;
}

/* cam_file lock held. The program may have unmapped the range, or put something else there: only a range that
 * still shows these buffers is removed. */
static void unmap(struct proc *p, struct cam_file *f)
{
    if (!f->bufs) return;
    bool locked = proc_mm_lock(p);
    struct vma *v = vma_find(p, f->at);
    if (v && v->obj == f->bufs && v->start == f->at && v->end == f->at + f->len) vma_remove(p, f->at, f->at + f->len);
    proc_mm_unlock(p, locked);
    camera_buffers_put(f->bufs);
    f->bufs = NULL;
}

/* ---- requests ---- */

static long modes_ioctl(struct cam_file *f, uint64_t arg, struct proc *p)
{
    struct cam_mode_list list;
    struct cam_mode modes[CAM_MODES_MAX];
    if (copy_from_user(p, &list, arg, sizeof(list))) return -C3_EFAULT;
    int n = camera_modes(f->cam, modes, list.max < CAM_MODES_MAX ? (int)list.max : CAM_MODES_MAX);
    if (n < 0) return n;
    list.count = (uint32_t)n;
    if (copy_to_user(p, list.out, modes, (size_t)n * sizeof(modes[0])) ||
        copy_to_user(p, arg, &list, sizeof(list))) return -C3_EFAULT;
    return 0;
}

/* cam_file lock held */
static long start_locked(struct cam_file *f, uint64_t arg, struct proc *p)
{
    struct cam_stream st;
    struct camera_buffers *b;
    if (copy_from_user(p, &st, arg, sizeof(st))) return -C3_EFAULT;
    unmap(p, f);                                    /* what a stream stopped by the system left */
    long r = camera_start(f->cam, st.mode, &b);
    if (r) return r;
    uint64_t size = camera_buffers_size(b);
    long at = map(p, b, size * CAM_BUFFERS);
    if (at < 0) {
        camera_stop(f->cam);
        camera_buffers_put(b);
        return at;
    }
    f->bufs = b;                                    /* the reference camera_start() gave */
    f->at = (uint64_t)at;
    f->len = size * CAM_BUFFERS;
    st.buf_size = (uint32_t)size;
    for (int i = 0; i < CAM_BUFFERS; i++) st.buf[i] = (uint64_t)at + i * size;
    if (copy_to_user(p, arg, &st, sizeof(st))) {
        camera_stop(f->cam);
        unmap(p, f);
        return -C3_EFAULT;
    }
    return 0;
}

static long frame_ioctl(struct cam_file *f, uint64_t arg, struct proc *p)
{
    struct cam_frame fr;
    if (copy_from_user(p, &fr, arg, sizeof(fr))) return -C3_EFAULT;
    uint64_t end = platform_time_us() + (uint64_t)fr.timeout_ms * 1000;
    long r;
    poll_begin();
    for (;;) {
        poll_watch(f->cam);                         /* watch first, then look */
        r = camera_take(f->cam, &fr);
        uint64_t now = platform_time_us();
        if (r != -C3_EAGAIN || now >= end) break;
        if (task_kill_pending() || signal_pending()) { r = -C3_EINTR; break; }
        poll_sleep((uint32_t)((end - now) / 1000 + 1));
    }
    poll_end();
    if (!r && copy_to_user(p, arg, &fr, sizeof(fr))) r = -C3_EFAULT;
    return r;
}

static long cam_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    struct cam_file *f = obj;
    long r = 0;
    switch (req) {
    case CAM_IOC_MODES: return modes_ioctl(f, arg, p);
    case CAM_IOC_FRAME: return frame_ioctl(f, arg, p);
    case CAM_IOC_START:
    case CAM_IOC_STOP:
        task_nokill_enter();
        rmutex_lock(&f->lock);
        if (req == CAM_IOC_START) r = start_locked(f, arg, p);
        else {
            camera_stop(f->cam);
            unmap(p, f);
        }
        rmutex_unlock(&f->lock);
        task_nokill_leave();
        return r;
    default:
        return -C3_ENOTTY;
    }
}

/* Also when the process ends; its mappings go with its memory, and a program that only closes keeps the pages
 * until it unmaps them or ends */
static void cam_close(void *obj)
{
    struct cam_file *f = obj;
    camera_close(f->cam);
    if (f->bufs) camera_buffers_put(f->bufs);
    kfree(f);
}

static unsigned cam_poll(void *obj)
{
    struct cam_file *f = obj;
    poll_watch(f->cam);
    return camera_poll(f->cam);
}

static const struct fdops cam_ops = { .ioctl = cam_ioctl, .close = cam_close, .poll = cam_poll };

/* ---- the calls ---- */

static long sys_cam_list(struct proc *p, const uint64_t *a)
{
    struct cam_info info[CAM_MAX];
    int n = camera_list(info, a[1] < CAM_MAX ? (int)a[1] : CAM_MAX, p->is_system);
    return n && copy_to_user(p, a[0], info, (size_t)n * sizeof(info[0])) ? -C3_EFAULT : n;
}
SYSCALL(C3_cam_list, PERM_NONE, sys_cam_list);

static long sys_cam_open(struct proc *p, const uint64_t *a)
{
    task_nokill_enter();                            /* nobody's until it is in the table */
    long r = -C3_ENOMEM;
    struct cam_file *f = kmalloc_owner(sizeof(*f), OWNER_KERNEL);
    if (f) {
        memset(f, 0, sizeof(*f));
        rmutex_init(&f->lock);
        r = camera_open((uint32_t)a[0], p->app_id, current_task->uid, p->is_system, &f->cam);
        if (!r) {
            r = proc_fd_install(p, &cam_ops, f);
            if (r < 0) camera_close(f->cam);
        }
        if (r < 0) kfree(f);
    }
    task_nokill_leave();
    return r;
}
SYSCALL(C3_cam_open, PERM_CAMERA, sys_cam_open);
