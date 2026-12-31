/* /proc/self/maps: the ranges of the calling process's memory, one line each as Linux writes them (docs/kernel/
 * memory-and-exec.md, "The list of ranges"). C libraries look for the [stack] line to learn where the first
 * thread's stack is.
 *
 * The text is made while it is read, a few lines at a time under the memory lock, and copied out without it: a
 * process may have thousands of ranges. Only a process's own map: that of another could not be walked safely, as
 * a process with one thread changes its ranges without the lock.
 *
 * /proc/self/cmdline is here too, by the same rule: the argument strings as they lie on the program's own stack,
 * each with its zero byte. A program that writes there changes what it reads, as on Linux. */
#include "proc.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "pagecache.h"
#include "ksync.h"
#include "sandbox.h"

#define LINE_ROOM  (96 + 4 * VPATH_MAX)     /* a line is never longer: a newline of a name takes four */
#define TEXT_BYTES (LINE_ROOM + 1024)

struct maps {
    struct rmutex lock;                     /* threads that read one descriptor */
    uint64_t next;                          /* ranges below this address are done */
    unsigned pos, len;                      /* what of 'text' is still to be read */
    char text[TEXT_BYTES];
};
_Static_assert(TEXT_BYTES > LINE_ROOM, "room for a line");

/* The name of a mapped file as p may see it. A sandboxed app can hold a descriptor of a file whose path it must
 * not learn (drag and drop), so outside the system, the programs and the apps' own folders it sees the last name. */
static const char *shown_name(const struct proc *p, const char *path)
{
    if (p->is_system || !strcmp(path, p->exe) || sbx_system_path(path) || !strncmp(path, "/system/", 8) ||
        !strncmp(path, "/bin/", 5) || !strncmp(path, "/data/apps/", 11) || !strncmp(path, "/data/codecs/", 13) ||
        strstr(path, "/.appdata/"))
        return path;
    const char *last = strrchr(path, '/');
    return last ? last + 1 : path;
}

/* The line of v, from address `from` on: ranges that were joined since the last piece begin below it */
static int line(char *b, const struct proc *p, const struct vma *v, uint64_t from)
{
    uint64_t start = v->start > from ? v->start : from;
    struct pgfile *file = vma_file(v);
    const char *name = "";
    unsigned long long ino = 0;
    if (file) {
        ino = pagecache_identity(file, &name);
        name = shown_name(p, name);
    }
    else if (v->start < USER_STACK_TOP && v->end > USER_STACK_TOP - USER_STACK_SIZE) name = "[stack]";
    else if (v->end > p->mem->brk_start && v->start < p->mem->brk && p->mem->brk > p->mem->brk_start)
        name = "[heap]";                    /* also when it was joined with what lies below */
    bool shared = v->kind == VMA_SHARED && !(v->ops && v->ops->cow);
    int n = ksnprintf(b, LINE_ROOM, "%08llx-%08llx %c%c%c%c %08llx %s %llu", (unsigned long long)start,
                      (unsigned long long)v->end, v->prot & MM_R ? 'r' : '-', v->prot & MM_W ? 'w' : '-',
                      v->prot & MM_X ? 'x' : '-', shared ? 's' : 'p', (unsigned long long)(v->ops ? v->off + (start - v->start) : 0),
                      "00:00", ino);        /* the device, as stat() gives it */
    if (*name) b[n++] = ' ';
    for (; *name && n + 5 < LINE_ROOM; name++) {    /* a newline in a name must not start a line */
        if (*name != '\n') b[n++] = *name;
        else { memcpy(b + n, "\\012", 4); n += 4; }
    }
    b[n++] = '\n';
    return n;
}

/* The next lines into m->text; none when the ranges are done */
static void fill(struct proc *p, struct maps *m)
{
    m->pos = m->len = 0;
    bool locked = proc_mm_lock(p);
    const struct vma *v = p->mem->vmas;
    int lo = 0, hi = p->mem->nvmas;
    while (lo < hi) {                       /* the first range that ends behind what is done */
        int mid = (lo + hi) / 2;
        if (v[mid].end <= m->next) lo = mid + 1;
        else hi = mid;
    }
    for (; lo < p->mem->nvmas && m->len + LINE_ROOM <= sizeof(m->text); lo++) {
        m->len += (unsigned)line(m->text + m->len, p, &v[lo], m->next);
        m->next = v[lo].end;
    }
    proc_mm_unlock(p, locked);
}

static long maps_read(void *obj, void *buf, size_t n)
{
    struct maps *m = obj;
    size_t done = 0;
    rmutex_lock(&m->lock);
    while (done < n) {
        if (m->pos == m->len) fill(proc_current(), m);
        if (m->pos == m->len) break;
        size_t part = m->len - m->pos < n - done ? m->len - m->pos : n - done;
        memcpy((char *)buf + done, m->text + m->pos, part);
        m->pos += (unsigned)part;
        done += part;
    }
    rmutex_unlock(&m->lock);
    return (long)done;
}

/* a read() of more than a page goes on to the next one */
static bool maps_more(void *obj) { return true; }
static void maps_close(void *obj) { kfree(obj); }
static bool maps_keep(void *obj) { return true; }        /* a restricted process keeps it: it shows only itself */

static const struct fdops maps_ops = { .read = maps_read, .close = maps_close, .more = maps_more, .keep = maps_keep };

/* A position in the argument strings; obj of a descriptor */
struct cmdline { uint64_t pos; };

static long cmdline_read(void *obj, void *buf, size_t n)
{
    struct cmdline *c = obj;
    struct proc *p = proc_current();
    uint64_t left = c->pos < p->mem->args_bytes ? p->mem->args_bytes - c->pos : 0;
    if (n > left) n = (size_t)left;
    if (n && copy_from_user(p, buf, p->mem->args + c->pos, n)) return -C3_EFAULT;
    c->pos += n;
    return (long)n;
}

static const struct fdops cmdline_ops = { .read = cmdline_read, .close = maps_close, .more = maps_more, .keep = maps_keep };

int self_path(const struct proc *p, uint64_t upath)
{
    char path[40], own[40];
    if (strncpy_from_user((struct proc *)p, path, upath, sizeof(path)) < 0 || strncmp(path, "/proc/", 6)) return SELF_NONE;
    const char *name = strchr(path + 6, '/');
    if (!name) return SELF_NONE;
    int what = !strcmp(name, "/maps") ? SELF_MAPS : !strcmp(name, "/cmdline") ? SELF_CMDLINE :
               !strcmp(name, "/exe") ? SELF_EXE : SELF_NONE;
    ksnprintf(own, sizeof(own), "/proc/%d%s", p->pid, name);
    return !strncmp(path + 6, "self/", 5) || !strcmp(path, own) ? what : SELF_NONE;
}

long self_open(struct proc *p, int what, int flags)
{
    task_nokill_enter();                    /* nobody's until it is in the table */
    long fd = -C3_ENOMEM;
    size_t size = what == SELF_MAPS ? sizeof(struct maps) : sizeof(struct cmdline);
    void *obj = kmalloc_owner(size, OWNER_KERNEL);
    if (obj) {
        memset(obj, 0, size);
        if (what == SELF_MAPS) rmutex_init(&((struct maps *)obj)->lock);
        fd = proc_fd_install(p, what == SELF_MAPS ? &maps_ops : &cmdline_ops, obj);
        if (fd < 0) kfree(obj);
        else proc_slot(p, (int)fd)->flags = (uint32_t)flags & PFD_CLOEXEC;
    }
    task_nokill_leave();
    return fd;
}
