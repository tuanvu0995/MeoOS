/* User memory: address ranges of a process, page faults, and copying between the kernel and a process.
 * The kernel never dereferences a user address. It finds the page behind it and uses the page's own
 * (kernel) address, so a bad pointer from an app gives -EFAULT, never a kernel fault. */
#include "proc.h"
#include "pagecache.h"
#include "../fs/vfs_locked.h"
#include "c3os_syscall.h"

static bool is_written(const struct vma *v) { return v->ops && v->ops->writeback; }

/* Write back the pages of [from, to) of a shared mapping that were written since last time: those that have the
 * right to write. They lose it first, so that a later write is seen again. With the memory lock, or the last
 * user of the memory. */
static void write_back(struct pmem *m, struct vma *v, uint64_t from, uint64_t to)
{
    void *run[PAGECACHE_RUN];
    int had[PAGECACHE_RUN];
    unsigned n = 0;
    uint64_t first = 0;
    bool whole = from <= v->start && to >= v->end, failed = false;
    if (from < v->start) from = v->start;
    if (to > v->end) to = v->end;
    task_nokill_enter();                /* a kill in between would leave pages that look written back */
    for (uint64_t va = from; va < to; va += PAGE_SIZE) {
        int prot;
        void *page = mm_lookup(&m->mm, va, &prot);
        bool written = page && ((prot & MM_W) || v->redo);
        if (written) {
            /* no core can write here any more when this returns: what is copied below is what was written */
            mm_protect(&m->mm, va, prot & ~MM_W);
            if (!n) first = va;
            had[n] = prot;
            run[n++] = page;
        }
        if (n && (!written || n == PAGECACHE_RUN || va + PAGE_SIZE >= to)) {
            /* A failure is kept on the file. The pages stay marked, to be tried again while they are there; `redo`
             * holds that also where the caller then takes the right to write away (mprotect). */
            if (v->ops->writeback(v->obj, v->off + (first - v->start), run, n)) {
                failed = true;
                for (unsigned k = 0; k < n; k++) mm_protect(&m->mm, first + k * PAGE_SIZE, had[k]);
            }
            n = 0;
        }
    }
    if (failed) v->redo = true;
    else if (whole) v->redo = false;
    task_nokill_leave();
}

/* ---- memory as a whole ---- */
/* The memories with `written` set, the newest first; interrupts masked. A memory stays in the list after its last
 * user is gone until that one has written it back, so that sync and shutdown can wait for it. */
static struct pmem *written_mems;
static uint32_t written_serial;

void pmem_set_written(struct pmem *m)
{
    irq_state_t f = arch_irq_save();
    if (!m->written) {
        m->written = true;
        m->written_serial = ++written_serial;
        m->next_written = written_mems;
        written_mems = m;
    }
    arch_irq_restore(f);
}

static void forget_written(struct pmem *m)
{
    irq_state_t f = arch_irq_save();
    struct pmem **link = &written_mems;
    while (*link && *link != m) link = &(*link)->next_written;
    if (*link) *link = m->next_written;
    arch_irq_restore(f);
}

struct pmem *pmem_new(int owner)
{
    struct pmem *m = kmalloc_owner(sizeof(*m), OWNER_KERNEL);
    if (!m) return NULL;
    memset(m, 0, sizeof(*m));
    rmutex_init(&m->lock);
    if (mm_create(&m->mm)) { kfree(m); return NULL; }
    m->refs = 1;
    m->owner = owner;
    return m;
}

void pmem_get(struct pmem *m)
{
    irq_state_t f = arch_irq_save();
    m->refs++;
    arch_irq_restore(f);
}

/* A window surface: mapped all at once by the compositor's grant to this process alone (proc/win.c) */
static bool is_surface(const struct vma *v) { return v->kind == VMA_SHARED && !v->ops; }

struct pmem *pmem_fork(struct proc *p, int owner)
{
    struct pmem *m = pmem_new(owner);
    if (!m) return NULL;
    bool locked = proc_mm_lock(p), ok = true, written = false;
    struct pmem *from = p->mem;
    if (from->nvmas) {
        m->vmas = kmalloc_owner((size_t)from->vma_cap * sizeof(*m->vmas), OWNER_KERNEL);
        ok = m->vmas != NULL;
        if (ok) m->vma_cap = from->vma_cap;
    }
    for (int i = 0; ok && i < from->nvmas; i++) {
        const struct vma *v = &from->vmas[i];
        if (is_surface(v)) continue;
        if (v->ops) v->ops->ref(v->obj);
        m->vmas[m->nvmas++] = *v;
        written |= is_written(v);
    }
    m->brk_start = from->brk_start;
    m->brk = from->brk;
    m->image_start = from->image_start;
    m->image_end = from->image_end;
    m->args = from->args;
    m->args_bytes = from->args_bytes;
    m->mem_max = from->mem_max;
    if (ok) ok = !mm_fork(&m->mm, &from->mm);
    for (int i = 0; ok && i < from->nvmas; i++)
        if (is_surface(&from->vmas[i]))
            mm_unmap(&m->mm, from->vmas[i].start, (unsigned)((from->vmas[i].end - from->vmas[i].start) / PAGE_SIZE));
    proc_mm_unlock(p, locked);
    /* The pages of a shared file that may be written are written back from here too, also those the parent had
     * marked written before the fork */
    if (ok && written) pmem_set_written(m);
    if (!ok) {
        pmem_put(m);                    /* gives back what was taken: references, pages, tables */
        return NULL;
    }
    return m;
}

void pmem_put(struct pmem *m)
{
    task_nokill_enter();                /* sync waits for the last user to take the memory off the list */
    irq_state_t f = arch_irq_save();
    bool last = !--m->refs;
    arch_irq_restore(f);
    if (!last) { task_nokill_leave(); return; }
    for (int i = 0; i < 2; i++) if (m->loading[i]) pagecache_unref(m->loading[i]);
    for (int i = 0; i < m->nvmas; i++)
        if (is_written(&m->vmas[i])) write_back(m, &m->vmas[i], m->vmas[i].start, m->vmas[i].end);
    if (m->written) forget_written(m);
    mm_destroy(&m->mm);                 /* first: the pages of an object are mapped until here */
    for (int i = 0; i < m->nvmas; i++)
        if (m->vmas[i].ops) m->vmas[i].ops->unref(m->vmas[i].obj);
    kfree(m->vmas);
    kfree(m);
    task_nokill_leave();
}

void proc_mem_set(struct proc *p, struct pmem *m)
{
    irq_state_t f = arch_irq_save();    /* a task switch reads the pointer */
    p->mem = m;
    if (current_task->proc == p) mm_switch(&m->mm);
    arch_irq_restore(f);
}

/* The index of the first range that ends above addr (p->mem->nvmas: none) */
static int vma_at(const struct proc *p, uint64_t addr)
{
    int lo = 0, hi = p->mem->nvmas;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (p->mem->vmas[mid].end <= addr) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

struct vma *vma_find(struct proc *p, uint64_t addr)
{
    int i = vma_at(p, addr);
    return i < p->mem->nvmas && p->mem->vmas[i].start <= addr ? &p->mem->vmas[i] : NULL;
}

bool vma_overlaps(struct proc *p, uint64_t start, uint64_t end)
{
    int i = vma_at(p, start);
    return i < p->mem->nvmas && p->mem->vmas[i].start < end;
}

/* Room for n more ranges */
static bool vma_room(struct proc *p, int n)
{
    if (p->mem->nvmas + n <= p->mem->vma_cap) return true;
    int cap = p->mem->vma_cap ? p->mem->vma_cap * 2 : 16;
    if (cap > PROC_VMAS) cap = PROC_VMAS;
    if (p->mem->nvmas + n > cap) return false;
    task_nokill_enter();                /* the new table is nobody's until it is in place */
    struct vma *t = kmalloc_owner((size_t)cap * sizeof(*t), OWNER_KERNEL);
    if (t) {
        if (p->mem->nvmas) memcpy(t, p->mem->vmas, (size_t)p->mem->nvmas * sizeof(*t));
        kfree(p->mem->vmas);
        p->mem->vmas = t;
        p->mem->vma_cap = cap;
    }
    task_nokill_leave();
    return t != NULL;
}

static void vma_insert(struct proc *p, int i, struct vma v)
{
    for (int j = p->mem->nvmas++; j > i; j--) p->mem->vmas[j] = p->mem->vmas[j - 1];
    p->mem->vmas[i] = v;
}

static void vma_delete(struct proc *p, int i)
{
    p->mem->nvmas--;
    for (int j = i; j < p->mem->nvmas; j++) p->mem->vmas[j] = p->mem->vmas[j + 1];
}

/* Cut the range that goes across addr in two */
static void vma_split(struct proc *p, uint64_t addr)
{
    int i = vma_at(p, addr);
    if (i == p->mem->nvmas || p->mem->vmas[i].start >= addr) return;
    struct vma tail = p->mem->vmas[i];
    if (tail.ops) {
        tail.off += addr - tail.start;
        tail.ops->ref(tail.obj);
    }
    tail.start = addr;
    p->mem->vmas[i].end = addr;
    vma_insert(p, i + 1, tail);
}

/* Anonymous neighbours with the same rights become one range */
static void vma_join(struct proc *p, int i)
{
    if (i + 1 >= p->mem->nvmas) return;
    struct vma *a = &p->mem->vmas[i], *b = &p->mem->vmas[i + 1];
    if (a->end != b->start || a->kind != VMA_ANON || b->kind != VMA_ANON || a->prot != b->prot) return;
    a->end = b->end;
    vma_delete(p, i + 1);
}

struct vma *vma_add(struct proc *p, uint64_t start, uint64_t end, int kind, int prot)
{
    if (start >= end || !user_range(start, end)) return NULL;
    if (vma_overlaps(p, start, end) || !vma_room(p, 1)) return NULL;
    int i = vma_at(p, start);
    vma_insert(p, i, (struct vma){ .start = start, .end = end, .kind = (uint8_t)kind, .prot = (uint16_t)prot });
    vma_join(p, i);
    if (i > 0) vma_join(p, i - 1);
    return vma_find(p, start);
}

bool vma_add_object(struct proc *p, uint64_t start, uint64_t end, int prot, const struct vma_ops *ops, void *obj,
                    uint64_t off)
{
    struct vma *v = vma_add(p, start, end, VMA_SHARED, prot);       /* shared ranges are never joined */
    if (!v) return false;
    v->ops = ops;
    v->obj = obj;
    v->off = off;
    return true;
}

int vma_remove(struct proc *p, uint64_t start, uint64_t end)
{
    if (!vma_room(p, 2)) return -C3_ENOMEM;
    vma_split(p, start);
    vma_split(p, end);
    int i = vma_at(p, start);
    while (i < p->mem->nvmas && p->mem->vmas[i].start < end) {
        struct vma gone = p->mem->vmas[i];
        if (is_written(&gone)) write_back(p->mem, &gone, gone.start, gone.end);
        vma_delete(p, i);
        mm_unmap(&p->mem->mm, gone.start, (unsigned)((gone.end - gone.start) / PAGE_SIZE));
        if (gone.ops) gone.ops->unref(gone.obj);
    }
    return 0;
}

int vma_discard(struct proc *p, uint64_t start, uint64_t end)
{
    int r = 0;
    uint64_t at = start;                /* up to here there is a range */
    for (int i = vma_at(p, start); i < p->mem->nvmas && p->mem->vmas[i].start < end; i++) {
        struct vma *v = &p->mem->vmas[i];
        if (v->start > at) r = -C3_ENOMEM;
        at = v->end;
        if (v->kind == VMA_SHARED && !v->ops) continue;     /* a window surface: its pages are never made again */
        if (v->ops && !v->ops->page) { r = -C3_EINVAL; continue; }      /* nor are these (include/proc.h) */
        uint64_t from = v->start > start ? v->start : start, to = v->end < end ? v->end : end;
        if (is_written(v)) write_back(p->mem, v, from, to);
        mm_unmap(&p->mem->mm, from, (unsigned)((to - from) / PAGE_SIZE));
    }
    return at < end ? -C3_ENOMEM : r;
}

bool vma_any_wx(struct proc *p)
{
    bool found = false, locked = proc_mm_lock(p);
    for (int i = 0; i < p->mem->nvmas && !found; i++)
        found = (p->mem->vmas[i].prot & (MM_W | MM_X)) == (MM_W | MM_X);
    proc_mm_unlock(p, locked);
    return found;
}

int vma_sync(struct proc *p, uint64_t start, uint64_t end)
{
    int r = 0, holes = 0;
    for (uint64_t at = start; at < end; ) {
        bool locked = proc_mm_lock(p);      /* one run of pages at a time: other threads go on in between */
        int i = vma_at(p, at);
        if (i >= p->mem->nvmas || p->mem->vmas[i].start >= end) {
            holes = -C3_ENOMEM;
            proc_mm_unlock(p, locked);
            break;
        }
        struct vma *v = &p->mem->vmas[i];
        if (v->start > at) { holes = -C3_ENOMEM; at = v->start; }
        uint64_t stop = v->end < end ? v->end : end;
        if (is_written(v)) {
            if (stop - at > PAGECACHE_RUN * PAGE_SIZE) stop = at + PAGECACHE_RUN * PAGE_SIZE;
            write_back(p->mem, v, at, stop);
            int e = v->ops->error(v->obj, &v->seen);
            if (e) r = e;
        }
        at = stop;
        proc_mm_unlock(p, locked);
    }
    return r ? r : holes;
}

/* A memory of another process is only looked at once it has had a mapping that can be written: its owner takes
 * the lock for every change from then on. A reference keeps it while it is worked on. One whose last user is just
 * giving it up is waited for: that one writes it back. Memories added after the call began are left alone, so it
 * ends however fast programs come and go. */
void proc_writeback_all(uint64_t ino)
{
    uint32_t upto = written_serial, done = 0;
    for (;;) {
        task_nokill_enter();                /* the reference is nobody's but ours */
        irq_state_t f = arch_irq_save();
        struct pmem *m = NULL;              /* the oldest one not looked at yet: the last match in the list */
        for (struct pmem *at = written_mems; at; at = at->next_written)
            if (at->written_serial > done && at->written_serial <= upto) m = at;
        bool going = m && !m->refs;
        if (m && !going) m->refs++;
        arch_irq_restore(f);
        if (m && !going) {
            rmutex_lock(&m->lock);
            for (int k = 0; k < m->nvmas; k++) {
                struct vma *v = &m->vmas[k];
                if (is_written(v) && (!ino || v->ops->file(v->obj) == ino)) write_back(m, v, v->start, v->end);
            }
            rmutex_unlock(&m->lock);
            done = m->written_serial;
            pmem_put(m);
        }
        task_nokill_leave();
        if (!m) return;
        if (going) task_sleep(2);
    }
}

static bool is_private(const struct vma *v) { return v->ops && v->ops->cow; }

int vma_protect(struct proc *p, uint64_t start, uint64_t end, int prot)
{
    int i = vma_at(p, start);
    for (uint64_t at = start; at < end; at = p->mem->vmas[i++].end)          /* all of it, and nothing shared */
        if (i >= p->mem->nvmas || p->mem->vmas[i].start > at || (p->mem->vmas[i].kind != VMA_ANON && !p->mem->vmas[i].ops))
            return -C3_ENOMEM;
    for (int j = vma_at(p, start); (prot & MM_W) && j < p->mem->nvmas && p->mem->vmas[j].start < end; j++)
        if (p->mem->vmas[j].prot & MM_NOWRITE) return -C3_EACCES;
    for (int j = vma_at(p, start); (prot & MM_X) && j < p->mem->nvmas && p->mem->vmas[j].start < end; j++) {
        const struct vma *v = &p->mem->vmas[j];
        /* a file's pages are never writable and executable; see code_may_generate() for the rest */
        if (v->kind == VMA_ANON ? !code_may_generate(p) : (prot & MM_W) || (v->prot & MM_NOEXEC)) return -C3_EACCES;
    }
    if (!vma_room(p, 2)) return -C3_ENOMEM;
    vma_split(p, start);
    vma_split(p, end);
    int first = vma_at(p, start);
    for (i = first; i < p->mem->nvmas && p->mem->vmas[i].start < end; i++) {
        struct vma *v = &p->mem->vmas[i];
        /* a package's process has had a chance to write into this view of a file: never code again */
        int written = (prot & MM_W) && (is_private(v) || is_written(v)) && (p->code & CODE_PACKAGE) ? MM_NOEXEC : 0;
        v->prot = (uint16_t)(prot | (v->prot & (MM_NOWRITE | MM_NOEXEC | MM_WC | MM_UC)) | written);
        if (is_written(v)) write_back(p->mem, v, v->start, v->end);     /* the right to write is about to go */
        /* Pages that are there already. A private file range may hold pages of the file itself: none of its
         * pages gets the right to write here, the fault that follows a write gives it (make_writable). */
        mm_protect_range(&p->mem->mm, v->start, v->end, is_private(v) || is_written(v) ? prot & ~MM_W : prot);
    }
    for (; i >= first && i > 0; i--) vma_join(p, i - 1);
    return 0;
}

uint64_t proc_mmap_find(struct proc *p, uint64_t len)
{
    uint64_t at = USER_MMAP_BASE;
    for (int i = vma_at(p, at); i < p->mem->nvmas && p->mem->vmas[i].start < at + len; i++) at = p->mem->vmas[i].end;
    return at + len <= USER_MMAP_END ? at : 0;
}

bool proc_spare(const struct proc *p) { return page_above(p && !p->is_system ? page_reserve_kb() : PROC_RESERVE_KB); }

/* A page for the process's own use. One process may not take everything: see proc_spare(). */
static void *own_page(struct proc *p)
{
    void *page = proc_spare(p) ? page_alloc(1) : NULL;
    if (!page) p->refused = REFUSED_POOL;
    return page;
}

/* A write to a page marked MM_COW (mm_fork). The caller holds the mm lock, so no new user can appear here; one
 * that goes away meanwhile (the other process unmapped it or ended) only leaves this one as the last. */
static bool cow_break(struct proc *p, const struct vma *v, uint64_t va, const void *page, int have)
{
    int prot = (v ? v->prot : (have | MM_W)) & ~(MM_COW | MM_SHARED | MM_KEEP);
    if (page_refs(page) == 1) return !mm_unshare(&p->mem->mm, va, prot);
    task_nokill_enter();                /* the copy is nobody's until it is mapped */
    void *copy = own_page(p);
    bool ok = copy != NULL;
    if (ok) {
        memcpy(copy, page, PAGE_SIZE);
        ok = !mm_map(&p->mem->mm, va, copy, prot);         /* drops this process's reference on the shared page */
        if (!ok) page_free(copy);
    }
    task_nokill_leave();
    return ok;
}

/* A write to a page of a private file range that is mapped read-only. A page of the file: the process gets its
 * copy. Its own copy already (mprotect() took the right away and gave it back): only the right to write. */
static bool make_writable(struct proc *p, const struct vma *v, uint64_t va, const void *page, int have)
{
    if (!(have & MM_SHARED)) {
        if (mm_protect(&p->mem->mm, va, v->prot)) return false;
        /* a fork child or parent has the page too: then it got the MM_COW mark instead of the right */
        int now = 0;
        const void *mine = mm_lookup(&p->mem->mm, va, &now);
        return !(now & MM_COW) || cow_break(p, v, va, mine, now);
    }
    task_nokill_enter();                /* the copy is nobody's until it is mapped */
    void *copy = own_page(p);
    bool ok = copy != NULL;
    if (ok) {
        memcpy(copy, page, PAGE_SIZE);
        ok = !mm_map(&p->mem->mm, va, copy, v->prot);       /* drops the reference on the file's page */
        if (!ok) page_free(copy);
    }
    task_nokill_leave();
    return ok;
}

/* The process touched an address without a page, or without the right to it. Memory of a process appears when
 * it is first used. */
static bool fault_in(struct proc *p, uint64_t addr, bool write, bool exec)
{
    uint64_t va = addr & ~(uint64_t)(PAGE_SIZE - 1);
    p->refused = 0;
    int prot;
    const void *there = mm_lookup(&p->mem->mm, va, &prot);
    struct vma *v = vma_find(p, addr);
    if (there) {             /* mapped: another thread was faster, a copy is due, or the access is not allowed */
        /* a private page shared since a fork: the last of its users writes in place, every other one copies.
         * Only a writable page gets the mark, so one with no range (a copied program segment) may be written again;
         * in a range, mprotect() may have taken writing away since. */
        if (write && (prot & MM_COW) && (prot & MM_R) && (!v || (v->prot & MM_W)))
            return cow_break(p, v, va, there, prot);
        if (write && (prot & MM_R) && !(prot & MM_W) && v && (v->prot & MM_W)) {
            if (is_private(v)) return make_writable(p, v, va, there, prot);
            if (is_written(v)) return !mm_protect(&p->mem->mm, va, v->prot);    /* from now on written back */
        }
        return (prot & MM_R) && (!write || (prot & MM_W)) && (!exec || (prot & MM_X));
    }
    if (!v || v->kind != VMA_ANON) return false;
    if (!(v->prot & MM_R) || (write && !(v->prot & MM_W)) || (exec && !(v->prot & MM_X))) return false;
    if (p->mem->mem_max && p->mem->mm.pages >= p->mem->mem_max) {      /* its own limit, set by whoever started it */
        p->refused = REFUSED_OWN_LIMIT;
        return false;
    }
    /* The page is nobody's until it is mapped: a task killed in between would take it along */
    task_nokill_enter();
    void *page = own_page(p);
    bool mapped = page && !mm_map(&p->mem->mm, va, page, v->prot);
    if (page && !mapped) page_free(page);
    task_nokill_leave();
    return mapped;
}

/* With the page of a fault in a file, map what the cache already has around it: a program and its libraries
 * would otherwise take a fault for every page of them. */
#define FAULT_AROUND 16u            /* pages, aligned */

static void map_around(struct proc *p, const struct vma *v, uint64_t va)
{
    uint64_t from = va & ~(uint64_t)(FAULT_AROUND * PAGE_SIZE - 1), to = from + FAULT_AROUND * PAGE_SIZE;
    if (from < v->start) from = v->start;
    if (to > v->end) to = v->end;
    for (uint64_t at = from; at < to; at += PAGE_SIZE) {
        int prot;
        if (mm_lookup(&p->mem->mm, at, &prot) || (p->mem->mem_max && p->mem->mm.pages >= p->mem->mem_max)) continue;
        if (!proc_spare(p)) return;
        void *page = v->ops->cached(v->obj, v->off + (at - v->start));
        if (!page) continue;
        if (mm_map(&p->mem->mm, at, page, (v->prot & ~MM_W) | MM_SHARED | MM_CLEAN)) { page_free(page); return; }
    }
}

static bool object_range(struct proc *p, uint64_t addr, bool write, bool exec, struct vma *out)
{
    const struct vma *v = vma_find(p, addr);
    if (!v || !v->ops || !(v->prot & MM_R) || (write && !(v->prot & MM_W)) || (exec && !(v->prot & MM_X))) return false;
    *out = *v;
    return true;
}

/* A first touch of a shared object's page. Getting it may sleep and read files, so the memory lock is given up
 * for that, with a reference on the object, and the range is looked up again: it may have changed. Entered
 * and left without the lock. */
static bool fault_object(struct proc *p, uint64_t addr, bool write, bool exec)
{
    uint64_t va = addr & ~(uint64_t)(PAGE_SIZE - 1);
    struct vma was, now;
    p->refused = 0;
    task_nokill_enter();                /* the reference and the page are nobody's if the thread is ended here */
    bool locked = proc_mm_lock(p);
    bool ok = object_range(p, addr, write, exec, &was) && was.ops->page;
    if (ok) was.ops->ref(was.obj);
    proc_mm_unlock(p, locked);
    if (ok) {
        uint64_t off = was.off + (va - was.start);
        void *page = was.ops->page(was.obj, off);
        if (!page && !proc_spare(p)) p->refused = REFUSED_POOL;
        locked = proc_mm_lock(p);
        ok = page && object_range(p, addr, write, exec, &now) && now.obj == was.obj && now.off + (va - now.start) == off;
        int prot;
        /* a page of a file that nobody mapped counted as free until now: the reserve is looked at again */
        if (ok && now.ops->cached && !mm_lookup(&p->mem->mm, va, &prot) && !proc_spare(p)) {
            p->refused = REFUSED_POOL;
            ok = false;
        }
        if (ok && !mm_lookup(&p->mem->mm, va, &prot)) {
            if (p->mem->mem_max && p->mem->mm.pages >= p->mem->mem_max) p->refused = REFUSED_OWN_LIMIT;
            if (p->refused) ok = false;
            else if (write && is_private(&now)) {       /* the copy at once, without a second fault */
                void *copy = own_page(p);
                if (copy) memcpy(copy, page, PAGE_SIZE);
                ok = copy && !mm_map(&p->mem->mm, va, copy, now.prot);
                if (copy && !ok) page_free(copy);
            } else {
                int rights = is_private(&now) || (is_written(&now) && !write) ? now.prot & ~MM_W : now.prot;
                if (now.ops->cached) rights |= MM_CLEAN;        /* a page of a file: synced when it was read */
                ok = !mm_map(&p->mem->mm, va, page, rights | MM_SHARED);
                if (ok) page = NULL;    /* the mapping has its reference */
            }
            if (ok && now.ops->cached) map_around(p, &now, va);
        }
        if (page) page_free(page);
        was.ops->unref(was.obj);
        proc_mm_unlock(p, locked);
    }
    task_nokill_leave();
    return ok;
}

/* While the machine goes down, what was written back stays all there is: a program that writes into a file
 * through memory sleeps until the power is gone. */
static void hold_writers(const struct proc *p)
{
    while (p->mem->written && system_shutting_down()) task_sleep(1000);
}

/* A fault found no memory while the file cache holds pages that are not written yet (write-back): those are the
 * pool's again once they are written. One run per hold of the file system's lock, until the process may have a page
 * again. Not by a task that is being ended, and not under the memory lock, which other threads of the process would
 * wait for: there the fault fails as before. True: something was written, try again. */
static bool write_out_dirty(struct proc *p)
{
    uint32_t left = pagecache_wb_dirty(), written = 0;
    const struct rmutex *mm = &p->mem->lock;
    if (!left || (mm->owner == current_task && mm->owner_serial == current_task->serial)) return false;
    while (left && !task_kill_pending()) {
        vfs_lock_io();
        uint32_t n = pagecache_wb_step();
        vfs_unlock_io();
        if (!n) break;
        written += n;
        left -= n < left ? n : left;
        if (proc_spare(p)) break;
    }
    return written != 0;
}

static bool fault(struct proc *p, uint64_t addr, bool write, bool exec)
{
    bool locked = proc_mm_lock(p);
    const struct vma *v = vma_find(p, addr);
    int prot;
    bool object = v && v->ops && !mm_lookup(&p->mem->mm, addr & ~(uint64_t)(PAGE_SIZE - 1), &prot);
    bool ok = !object && fault_in(p, addr, write, exec);
    proc_mm_unlock(p, locked);
    return object ? fault_object(p, addr, write, exec) : ok;
}

bool proc_fault(struct proc *p, uint64_t addr, bool write, bool exec)
{
    if (write) hold_writers(p);
    if (fault(p, addr, write, exec)) return true;
    /* the process is ended for this only after the second try */
    return p->refused == REFUSED_POOL && write_out_dirty(p) && fault(p, addr, write, exec);
}

bool user_pin(void *page, unsigned npages)
{
    struct uthread *u = uthread_current();
    uint8_t *base = (uint8_t *)((uintptr_t)page & ~(uintptr_t)(PAGE_SIZE - 1));
    if (!page_is_pool(base)) return true;       /* the system image: never freed */
    task_nokill_enter();
    u->pinned = base;
    u->npinned = 0;
    while (u->npinned < npages && page_ref(base + (size_t)u->npinned * PAGE_SIZE)) u->npinned++;
    bool ok = u->npinned == npages;
    if (!ok) user_unpin();
    task_nokill_leave();
    return ok;
}

void user_unpin(void)
{
    struct uthread *u = uthread_current();
    task_nokill_enter();
    if (u->pinned) page_free_n(u->pinned, u->npinned);
    u->pinned = NULL;
    u->npinned = 0;
    task_nokill_leave();
}

/* The trap handler is about to end the process because proc_fault() answered false. If memory was the
 * reason, say so and record EXIT_LIMIT (before the handler records its plain fault). Not called on the kernel's
 * own path to user memory (user_page): there the system call fails with -EFAULT and the process lives on. */
void proc_fault_fatal(struct proc *p, uint64_t addr)
{
    if (p->refused == REFUSED_OWN_LIMIT)
        kprintf("[proc] %s (pid %d): memory limit of %u MB reached, ending it\n", current_task->name, p->pid,
                (unsigned)(p->mem->mem_max / 256));
    else if (p->refused == REFUSED_POOL)
        kprintf("[proc] %s (pid %d): out of memory with %u MB in use, ending it\n", current_task->name, p->pid,
                (unsigned)(p->mem->mm.pages / 256));
    if (p->refused) task_exit_note(current_task, 128 + 11, EXIT_LIMIT, addr);
}

/* The page if it is there or can be made without giving up the memory lock */
static void *page_locked(struct proc *p, uint64_t uaddr, bool write)
{
    if (!user_addr(uaddr)) return NULL;
    uint64_t va = uaddr & ~(uint64_t)(PAGE_SIZE - 1);
    int prot = 0;
    uint8_t *pg = mm_lookup(&p->mem->mm, va, &prot);
    if (!pg || (write && !(prot & MM_W))) {                 /* a page of a private file is copied first */
        if (!fault_in(p, uaddr, write, false)) return NULL;
        pg = mm_lookup(&p->mem->mm, va, &prot);
        if (!pg) return NULL;
    }
    if (!(prot & MM_R) || (write && !(prot & MM_W))) return NULL;
    /* The kernel reaches the page through its own write-back mapping: a second kind of access to memory the
     * program has write combining or uncached would lose or corrupt data */
    if (prot & (MM_WC | MM_UC)) return NULL;
    return pg + (uaddr & (PAGE_SIZE - 1));
}

void *user_page_held(struct proc *p, uint64_t uaddr, bool write, bool *locked)
{
    static bool told;
    if (vfs_names_held() && !told) {                /* the order of include/proc.h is broken: find the caller */
        told = true;
        kprintf("[proc] BUG: system call %s touches user memory while holding the names lock\n", current_task->name);
    }
    for (bool again = true;;) {
        *locked = proc_mm_lock(p);
        p->refused = 0;
        void *k = page_locked(p, uaddr, write);
        if (k) return k;
        const struct vma *v = vma_find(p, uaddr);
        int prot;
        bool object = v && v->ops && !mm_lookup(&p->mem->mm, uaddr & ~(uint64_t)(PAGE_SIZE - 1), &prot);
        proc_mm_unlock(p, *locked);
        *locked = false;
        if (object && fault_object(p, uaddr, write, false)) continue;
        if (!again || p->refused != REFUSED_POOL || !write_out_dirty(p)) return NULL;
        again = false;
    }
}

void *user_page(struct proc *p, uint64_t uaddr, bool write)
{
    bool locked;
    void *k = user_page_held(p, uaddr, write, &locked);
    if (k) proc_mm_unlock(p, locked);
    return k;
}

void *user_page_next(struct proc *p, uint64_t uaddr, bool write) { return page_locked(p, uaddr, write); }

static int user_copy(struct proc *p, uint64_t uaddr, void *kbuf, size_t n, int dir)
{
    uint8_t *k = kbuf;
    while (n) {
        size_t chunk = PAGE_SIZE - (size_t)(uaddr & (PAGE_SIZE - 1));
        if (chunk > n) chunk = n;
        bool locked;                    /* keeps the page where it is while it is copied */
        uint8_t *u = user_page_held(p, uaddr, dir != 0, &locked);
        if (!u) return -C3_EFAULT;
        if (dir == 0) memcpy(k, u, chunk);
        else if (dir == 1) memcpy(u, k, chunk);
        else memset(u, 0, chunk);
        proc_mm_unlock(p, locked);
        if (k) k += chunk;
        uaddr += chunk; n -= chunk;
    }
    return 0;
}

int copy_from_user(struct proc *p, void *dst, uint64_t uaddr, size_t n) { return user_copy(p, uaddr, dst, n, 0); }
int copy_to_user(struct proc *p, uint64_t uaddr, const void *src, size_t n) { return user_copy(p, uaddr, (void *)(uintptr_t)src, n, 1); }
int clear_user(struct proc *p, uint64_t uaddr, size_t n) { return user_copy(p, uaddr, NULL, n, 2); }

long strncpy_from_user(struct proc *p, char *dst, uint64_t uaddr, size_t max)
{
    size_t len = 0;
    while (len < max) {
        size_t chunk = PAGE_SIZE - (size_t)(uaddr & (PAGE_SIZE - 1));
        bool locked, end = false;
        const char *u = user_page_held(p, uaddr, false, &locked);
        if (!u) return -C3_EFAULT;
        for (size_t i = 0; i < chunk && len < max; i++) {
            dst[len] = u[i];
            if (!u[i]) { end = true; break; }
            len++;
        }
        proc_mm_unlock(p, locked);
        if (end) return (long)len;
        uaddr += chunk;
    }
    if (max) dst[max - 1] = 0;
    return -C3_ENAMETOOLONG;
}
