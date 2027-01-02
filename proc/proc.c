/* Processes: creation and destruction, file descriptors, the shared system page, /proc/procs */
#include "winscale.h"
#include "proc.h"
#include "pgrp.h"
#include "sockfam.h"
#include "devfile.h"
#include "gpu.h"
#include "composer.h"
#include "ksync.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "pty.h"
#include "settings.h"
#include "win.h"
#include "poll.h"
#include "monocypher.h"         /* crypto_wipe() */

/* ---- the terminal of a command as Linux programs set it (termios) ---- */
#define TERMIOS_IFLAG 0         /* offsets in Linux's struct termios */
#define TERMIOS_LFLAG 12
#define TERMIOS_CC    17
#define L_ICRNL  0x100u
#define L_ISIG   0x1u
#define L_ICANON 0x2u
#define L_ECHO   0x8u
#define L_VMIN   6

/* The settings of a terminal nobody has touched: lines, echo, signals */
static const uint8_t termios_default[36] = {
    0x00, 0x05, 0, 0,   0x05, 0, 0, 0,   0xbf, 0, 0, 0,   0x3b, 0x8a, 0, 0,    /* ICRNL IXON, OPOST ONLCR, ... */
    0,  3, 28, 127, 21, 4, 0, 1,                              /* line, then cc: INTR QUIT ERASE KILL EOF TIME MIN */
};

static uint32_t termios_word(const uint8_t *t, int at)
{
    uint32_t v;
    memcpy(&v, t + at, sizeof(v));
    return v;
}

/* Without ICANON: the keys as they arrive, at least one of them unless the program asked not to wait */
static long tty_read_keys(struct tty *t, const struct app_termios *tm, char *buf, size_t n)
{
    if (!t->avail(t) && !app_input_ended()) {
        if (tm->nonblock) return -C3_EAGAIN;
        if (!tm->linux_termios[TERMIOS_CC + L_VMIN]) return 0;
    }
    size_t got = 0;
    do {
        int c = tty_getc(t);
        if (c < 0) break;
        if (c == '\r' && (termios_word(tm->linux_termios, TERMIOS_IFLAG) & L_ICRNL)) c = '\n';
        buf[got] = (char)c;
        if (termios_word(tm->linux_termios, TERMIOS_LFLAG) & L_ECHO) t->write(t, buf + got, 1);
        got++;
    } while (got < n && t->avail(t) > 0);
    return (long)got;
}

/* TCSETS, TCSETSW, TCSETSF: output is not held back, so only the last one differs, by dropping what was typed */
static long tty_set_termios(unsigned long req, uint64_t arg, struct proc *p)
{
    struct tty *t = current_task->tty;
    struct app_termios *tm = app_termios(t);
    if (!tm) return -C3_ENOTTY;
    uint8_t new[sizeof(tm->linux_termios)];
    if (copy_from_user(p, new, arg, sizeof(new))) return -C3_EFAULT;
    if (req == 0x5404) while (t->avail(t) > 0 && tty_getc(t) >= 0) { }
    memcpy(tm->linux_termios, new, sizeof(new));
    tm->set = true;
    app_raw(!(termios_word(new, TERMIOS_LFLAG) & L_ISIG));         /* Ctrl-C is then a key like any other */
    return 0;
}

static long tty_nonblock(void *obj, bool on)
{
    struct app_termios *tm = app_termios(current_task->tty);
    if (tm) tm->nonblock = on;
    return 0;
}

/* ---- file descriptors ---- */
static long tty_read(void *obj, void *buf, size_t n)
{
    struct tty *t = current_task->tty;
    if (!t || !n) return 0;
    if (t->pipe) return shell_stdin_read(t, buf, (int)n);       /* piped input: bytes as they come, 0 at its end */
    if (app_in_background()) return 0;                          /* no keyboard for a background program */
    const struct app_termios *tm = app_termios(t);
    if (tm && tm->set && !(termios_word(tm->linux_termios, TERMIOS_LFLAG) & L_ICANON)) return tty_read_keys(t, tm, buf, n);
    bool echo = !tm || !tm->set || (termios_word(tm->linux_termios, TERMIOS_LFLAG) & L_ECHO);
    /* a terminal: one edited line at a time, as a Unix terminal in its default mode */
    char line[256];
    int len = shell_read_line(t, line, (int)(n < sizeof(line) - 1 ? n : sizeof(line) - 1), echo);
    if (len >= 0) {
        line[len++] = '\n';
        if ((size_t)len > n) len = (int)n;
        memcpy(buf, line, (size_t)len);
    } else len = 0;                                             /* Ctrl-D or no terminal: end of input */
    crypto_wipe(line, sizeof(line));                            /* a typed line may be a password */
    return len;
}

static long tty_write(void *obj, const void *buf, size_t n)
{
    struct tty *t = current_task->tty;
    if (t && t->gone && *t->gone) proc_exit(128 + 13);          /* the reader of its pipe has gone: as SIGPIPE */
    if (t) t->write(t, buf, (int)n);
    else for (size_t i = 0; i < n; i++) kprintf("%c", ((const char *)buf)[i]);
    return (long)n;
}

/* Descriptor 2: the error stream of the terminal, where the shell keeps errors out of pipes and "> file" */
static long tty_write_error(void *obj, const void *buf, size_t n)
{
    struct tty *t = current_task->tty;
    if (!t || !t->err) return tty_write(obj, buf, n);
    t->err->write(t->err, buf, (int)n);
    return (long)n;
}

static long tty_ioctl(void *obj, unsigned long req, uint64_t arg, struct proc *p)
{
    if (req == 0x5413) {                                        /* TIOCGWINSZ */
        int cols = 80, rows = 24;                               /* a terminal that cannot say (serial console) */
        tty_winsize(current_task->tty, &cols, &rows);           /* the pty behind this process, if it has one */
        uint16_t ws[4] = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
        return copy_to_user(p, arg, ws, sizeof(ws));
    }
    if (req == 0x540F) return pgrp_foreground(p, arg);          /* TIOCGPGRP */
    if (req == 0x5410) return pgrp_set_foreground(p, arg);      /* TIOCSPGRP */
    if (req == 0x5401) {                                        /* TCGETS */
        const struct app_termios *tm = app_termios(current_task->tty);
        /* Linux's kernel struct, not a C library's larger one: a caller may pass no more room than this */
        return copy_to_user(p, arg, tm && tm->set ? tm->linux_termios : termios_default, sizeof(termios_default));
    }
    if (req >= 0x5402 && req <= 0x5404) return tty_set_termios(req, arg, p);
    return -C3_ENOTTY;
}

/* Readable: there are characters, or there is nothing to wait for. A read from a terminal in line mode still
 * waits for the Enter that ends the line. */
static unsigned tty_poll(void *obj)
{
    struct tty *t = current_task->tty;
    if (!t) return POLLIN | POLLOUT;
    poll_watch(t);
    if (t->input_key) poll_watch(t->input_key);
    return POLLOUT | (app_input_ended() || (t->avail && t->avail(t) > 0) ? POLLIN : 0);
}

static const struct fdops tty_ops = { .read = tty_read, .write = tty_write, .ioctl = tty_ioctl, .nonblock = tty_nonblock, .poll = tty_poll };
static const struct fdops tty_error_ops =
    { .read = tty_read, .write = tty_write_error, .ioctl = tty_ioctl, .nonblock = tty_nonblock, .poll = tty_poll };

/* /dev/tty: the caller's own terminal, whatever its descriptors 0 to 2 lead to; ENXIO for one that has none */
static int devtty_open(void *ctx, const struct proc *p, int flags, void **obj)
{
    return current_task->tty ? 0 : -C3_ENXIO;
}
static const struct fdops devtty_ops = { .open = devtty_open, .read = tty_read, .write = tty_write, .ioctl = tty_ioctl,
                                         .nonblock = tty_nonblock, .poll = tty_poll };

/* The table is changed with interrupts masked: threads change it at the same time */
static bool same_object(const struct pfd *a, const struct pfd *b)
{
    return a->kind != PFD_FREE && a->ops == b->ops && a->obj == b->obj;
}

/* Is the object of f in no slot and held by no thread? Interrupts masked. */
static bool unused(const struct proc *p, const struct pfd *f)
{
    for (int i = 0; i < p->fd_slots; i++) if (same_object(proc_slot(p, i), f)) return false;
    for (const struct uthread *u = &p->first; u; u = u->next) if (same_object(&u->held, f)) return false;
    return true;
}

/* The last reference of p to f's object went */
static void close_object(struct proc *p, const struct pfd *f)
{
    if (f->flags & PFD_GIVEN) filepick_fd_closed(p, f);       /* before the close: the file is still open */
    if (f->ops && f->ops->close) f->ops->close(f->obj);
}

/* f was taken out of a slot or given back by a thread: close the object if that was the last reference.
 * Called with the mask f came with, so that only one of two that drop at once sees the last reference. */
static void drop(struct proc *p, struct pfd f, irq_state_t mask)
{
    bool last = f.kind != PFD_FREE && unused(p, &f);
    arch_irq_restore(mask);
    if (last) close_object(p, &f);
}

void proc_fd_release(struct proc *p, struct uthread *u)
{
    if (u->held.kind == PFD_FREE) return;
    task_nokill_enter();                /* between the last reference and the close the object is nobody's */
    irq_state_t mask = arch_irq_save();
    struct pfd f = u->held;
    u->held.kind = PFD_FREE;
    drop(p, f, mask);
    task_nokill_leave();
}

struct pfd *proc_fd(struct proc *p, int fd)
{
    if (!proc_fd_used(p, fd)) return NULL;
    if (proc_alone()) return proc_slot(p, fd);
    struct uthread *u = uthread_current();
    proc_fd_release(p, u);
    irq_state_t mask = arch_irq_save();
    u->held = *proc_slot(p, fd);
    arch_irq_restore(mask);
    return u->held.kind != PFD_FREE ? &u->held : NULL;
}

bool proc_fd_reserve(struct proc *p, int fd)
{
    while (fd >= p->fd_slots) {
        int slots = p->fd_slots;
        task_nokill_enter();                /* the piece is nobody's until it is in the table */
        struct pfd *piece = kmalloc_owner(PROC_FD_CHUNK * sizeof(*piece), OWNER_KERNEL);
        if (piece) {
            memset(piece, 0, PROC_FD_CHUNK * sizeof(*piece));
            irq_state_t mask = arch_irq_save();
            bool mine = p->fd_slots == slots;       /* else another thread has added it */
            if (mine) {
                p->more_fds[slots / PROC_FD_CHUNK - 1] = piece;
                p->fd_slots = (uint16_t)(slots + PROC_FD_CHUNK);
            }
            arch_irq_restore(mask);
            if (!mine) kfree(piece);
        }
        task_nokill_leave();
        if (!piece) return false;
    }
    return true;
}

/* Put f into the lowest free slot from `lowest` on. Looking and taking are one step: two threads never get the
 * same number. The number, or -EMFILE at the process's limit (or without memory for more of the table). */
static int claim(struct proc *p, struct pfd f, int lowest)
{
    for (;;) {
        int fd = -C3_EMFILE;
        irq_state_t mask = arch_irq_save();
        int slots = p->fd_slots, limit = p->fd_limit;
        for (int i = lowest; i < slots && i < limit && fd < 0; i++) {
            if (proc_slot(p, i)->kind != PFD_FREE) continue;
            *proc_slot(p, i) = f;
            fd = i;
        }
        arch_irq_restore(mask);
        int next = lowest > slots ? lowest : slots;
        if (fd >= 0 || next >= limit || !proc_fd_reserve(p, next)) return fd;
    }
}

int proc_fd_install(struct proc *p, const struct fdops *ops, void *obj)
{
    return claim(p, (struct pfd){ ops, obj, PFD_OTHER, 0 }, 0);
}

int proc_fd_dup(struct proc *p, const struct pfd *f, int lowest)
{
    struct pfd copy = *f;
    copy.flags &= ~PFD_CLOEXEC;
    return claim(p, copy, lowest);
}

/* drop() for a slot that was given up: with it go p's record locks on the file. That happens after the slot is
 * free, so a thread that is taking such a lock sees that the descriptor is gone (proc/filelock.c). */
static void drop_slot(struct proc *p, struct pfd f, irq_state_t mask)
{
    bool last = f.kind != PFD_FREE && unused(p, &f);
    uint32_t node = filelock_node(&f);
    arch_irq_restore(mask);
    if (node) filelock_closed(p, node);
    if (last) close_object(p, &f);
}

/* Close a descriptor. Duplicates (dup, dup3, F_DUPFD) are slots with the same object: the object is closed
 * when its last slot goes and no thread is using it. The slot is given up first, so a second call after a
 * killed first one is harmless. */
void proc_fd_close(struct proc *p, int fd)
{
    if (!proc_fd_used(p, fd)) return;
    task_nokill_enter();                /* between the last reference and the close the object is nobody's */
    irq_state_t mask = arch_irq_save();
    struct pfd f = *proc_slot(p, fd);
    proc_slot(p, fd)->kind = PFD_FREE;
    drop_slot(p, f, mask);
    task_nokill_leave();
}

/* slot fd becomes a second descriptor of f's object; what it was is closed (dup3) */
void proc_fd_set(struct proc *p, int fd, const struct pfd *f)
{
    task_nokill_enter();
    irq_state_t mask = arch_irq_save();
    struct pfd old = *proc_slot(p, fd);
    *proc_slot(p, fd) = *f;
    drop_slot(p, old, mask);
    task_nokill_leave();
}

/* ---- the system image: programs linked into the read-only kernel image ---- */
extern const struct sysapp sysapps[];           /* generated: $(BUILD)/sysimg.S, ends with a NULL name */

const struct sysapp *sysimg_at(int i)
{
    for (int k = 0; sysapps[k].name; k++) if (k == i) return &sysapps[k];
    return NULL;
}

const struct sysapp *sysimg_find(const char *name)
{
    for (int k = 0; sysapps[k].name; k++) if (!strcmp(sysapps[k].name, name)) return &sysapps[k];
    return NULL;
}

/* ---- the shared read-only page ---- */
#include "appicon.h"
#include "gfx.h"
#include "pathbuf.h"
extern const uint8_t __fonts_start[], __fonts_end[];
static struct c3_syspage *syspage;

void *syspage_addr(void) { return syspage; }

/* An atlas of the font section as programs see it */
static struct c3_font_info font_info(const struct gfx_font *f)
{
    return (struct c3_font_info){ .glyphs = USER_FONT_BASE + (uint64_t)((const uint8_t *)f->glyphs - __fonts_start),
                                  .bits = USER_FONT_BASE + (uint64_t)(f->bits - __fonts_start), .count = f->count,
                                  .ascent = f->ascent, .descent = f->descent, .advance = f->advance };
}

void syspage_init(void)
{
    syspage = page_alloc(1);
    if (!syspage) return;
    syspage->magic = C3_SYSPAGE_MAGIC;
    syspage->abi = 1;
    syspage->timer_hz = arch_counter_hz();
    win_screen_size(&syspage->screen_w, &syspage->screen_h);
    _Static_assert(sizeof(syspage->fonts) / sizeof(syspage->fonts[0]) == GFX_FONT_COUNT, "a face the programs cannot see");
    for (int i = 0; i < GFX_FONT_COUNT; i++) {
        syspage->fonts[i] = font_info(&gfx_fonts[i]);
    }
    atlas_syspage(syspage);
    syspage->ui_scale = (uint32_t)win_ui_scale();
    syspage->appicons = atlas_art_user();
    syspage_tick();
}

/* Called from the timer interrupt: a few loads and compares */
void syspage_tick(void)
{
    if (!syspage) return;
    uint32_t v = settings_version();
    if (v != syspage->settings_version) syspage->settings_version = v;
    extern int64_t clock_offset_us_get(bool *known);
    bool known;
    int64_t off = clock_offset_us_get(&known);
    syspage->realtime_offset_us = off;
    syspage->clock_known = known;
    syspage->gui = win_available();
    win_screen_size(&syspage->screen_w, &syspage->screen_h);      /* the display server learns it after start-up */
    syspage->ui_scale = (uint32_t)win_ui_scale();
}

/* ---- life cycle ---- */
void procs_init(void)
{
    mm_init();
    sysimg_release();                   /* before any process: the disk is there by now */
    syspage_init();
    syscall_init();
    devfile_register("tty", &devtty_ops, NULL, 0, DEV_NUMBER(5, 0));
    composer_init();
    uint32_t total, free_kb;
    page_stats(&total, &free_kb);
    int n = 0;
    while (sysimg_at(n)) n++;
    kprintf("[proc] user processes: %u MB page pool, %d system apps in the image\n", (unsigned)(total / 1024), n);
}

void procs_start(void)
{
    ktimer_init();                  /* the "timer" task: timerfd wakes through it */
}

void proc_fds_init(struct proc *p)
{
    for (int i = 0; i < 3; i++) { p->fds[i].ops = i == 2 ? &tty_error_ops : &tty_ops; p->fds[i].kind = PFD_TTY; }
}

/* ---- descriptors handed to a new process ---- */
static long null_read(void *obj, void *buf, size_t n) { return 0; }
static long null_write(void *obj, const void *buf, size_t n) { return (long)n; }
static bool null_ref(void *obj) { return true; }
static const struct fdops null_ops = { .read = null_read, .write = null_write, .ref = null_ref, .keep = null_ref };

void proc_fds_start(struct proc *p, const struct proc_handover *h)
{
    for (int i = 0; i < 3; i++) p->fds[i] = (struct pfd){ &null_ops, NULL, PFD_OTHER, 2 };
    for (int i = 0; i < h->count; i++) p->fds[h->item[i].fd] = h->item[i].pfd;
}

#define O_ACCESS_MODE 3     /* Linux O_ACCMODE; 0 = opened for reading only */

bool proc_fds_seal(struct proc *p)
{
    for (int i = 0; i < p->fd_slots; i++) {
        const struct pfd *f = proc_slot(p, i);
        if (f->kind == PFD_FREE || f->kind == PFD_TTY) continue;
        if (f->kind == PFD_FILE && !(f->flags & O_ACCESS_MODE) && (!f->ops->keep || f->ops->keep(f->obj))) continue;
        if (f->kind == PFD_OTHER && f->ops && f->ops->keep && f->ops->keep(f->obj)) continue;
        return false;
    }
    for (int i = 0; i < p->fd_slots; i++)
        if (proc_slot(p, i)->kind == PFD_TTY) *proc_slot(p, i) = (struct pfd){ &null_ops, NULL, PFD_OTHER, 2 };
    return true;
}

/* A confined process keeps its sockets. Its standard descriptors go to nowhere (they may be a log file or a
 * terminal, outside its folders), and anything else that is open refuses the call. */
bool proc_fds_confine(struct proc *p)
{
    for (int i = 3; i < p->fd_slots; i++) {
        const struct pfd *f = proc_slot(p, i);
        if (f->kind != PFD_FREE && !(f->kind == PFD_OTHER && sock_fd_is_inet(f))) return false;
    }
    for (int i = 0; i < 3; i++) {
        if (proc_slot(p, i)->kind == PFD_OTHER && sock_fd_is_inet(proc_slot(p, i))) continue;
        proc_fd_close(p, i);
        *proc_slot(p, i) = (struct pfd){ &null_ops, NULL, PFD_OTHER, 2 };
    }
    return true;
}

/* One close per distinct object, as one reference was taken per object */
void proc_handover_release(struct proc_handover *h)
{
    for (int i = 0; i < h->count; i++) {
        const struct pfd *f = &h->item[i].pfd;
        bool seen = false;
        for (int j = 0; j < i; j++) seen |= h->item[j].pfd.ops == f->ops && h->item[j].pfd.obj == f->obj;
        if (!seen && f->ops && f->ops->ref && f->ops->close) f->ops->close(f->obj);
    }
    h->count = 0;
}

/* Run user code until the process ends. execve() leaves user_run() too, with a new image to run. */
static long run_images(struct proc *p, long code)
{
    uint64_t pc, sp;
    while (proc_exec_switch(p, &pc, &sp)) code = user_run(pc, sp, p->kctx);
    return code;
}

long proc_user_run(struct proc *p, uint64_t pc, uint64_t sp)
{
    arch_proc_enter(p);
    return run_images(p, user_run(pc, sp, p->kctx));
}

long proc_user_run_frame(struct proc *p, const uint64_t *frame)
{
    return run_images(p, user_run_frame(frame, p->kctx));
}

/* End the calling process, from whichever of its threads */
void proc_exit(int code)
{
    struct proc *p = proc_current();
    if (current_task->flags & TF_THREAD) {      /* a fault or a broken pipe: what this thread recorded */
        bool set = current_task->exit_set;
        proc_group_exit(p, code, set ? current_task->exit.reason : EXIT_NORMAL, set ? current_task->exit.addr : 0);
    }
    user_return(p->kctx, code);
}

/* Release a process. Every step first forgets the resource and then frees it, so if the task is killed
 * half way through (it never runs again), the reaper can simply call this again. */
void proc_destroy(struct task *t)
{
    struct proc *p = t->proc;
    if (!p) return;
    task_nokill_enter();                /* not ended half way: a second run would free the pages again */
    irq_state_t mask = arch_irq_save();
    p->leaving = true;                  /* from here on no other thread sends this one back into user_run() */
    t->flags &= (uint8_t)~TF_EXIT;
    arch_irq_restore(mask);
    if (t == current_task) {            /* the reaper comes only when they are gone */
        task_threads_end();
        while (t->threads) sem_wait(&t->child_ended);
    }
    proc_thread_release(p, &p->first);
    proc_exec_discard(p);
    arch_proc_gone(p);
    proc_vfork_done(p);                 /* off the borrowed memory: the lender may go on */
    task_children_drop(t);              /* the children of this process end with it */
    perm_proc_exit(p);
    filepick_proc_exit(p);              /* before its descriptors close: a Save not committed is removed */
    composer_proc_end(p);
    signal_proc_gone(p);
    for (int i = 0; i < p->fd_slots; i++) proc_fd_close(p, i);
    while (p->fd_slots > PROC_FD_CHUNK) {               /* forgotten first, then freed: this may run again */
        struct pfd **piece = &p->more_fds[p->fd_slots / PROC_FD_CHUNK - 2], *gone = *piece;
        p->fd_slots -= PROC_FD_CHUNK;
        *piece = NULL;
        kfree(gone);
    }
    if (p->mem->owner == p->pid) p->mem->owner = 0;     /* whoever still uses it is counted with it */
    pmem_put(p->mem);
    p->mem = NULL;
    void *fp = p->first.fpstate;
    p->first.fpstate = NULL;
    kfree(fp);
    kfree(p->confine);
    proc_windows_free(p);
    if (p->manifest && p->manifest_owned) { void *m = (void *)(uintptr_t)p->manifest; p->manifest = NULL; kfree(m); }
    irq_state_t f = arch_irq_save();
    t->proc = t->thread = NULL;
    arch_irq_restore(f);
    kfree(p);
    task_nokill_leave();
}

void task_proc_reap(struct task *t) { proc_destroy(t); }

int proc_find_app(const char *app_id, uint32_t *serial)
{
    int found = -1;
    irq_state_t f = arch_irq_save();            /* a process must not be freed while we read it */
    for (int i = 1; i < MAX_TASKS && found < 0; i++) {
        const struct task *t = &tasks[i];
        const struct proc *p = t->proc;
        if (p && t->state != T_FREE && t->state != T_ZOMBIE && !strcmp(p->app_id, app_id)) { found = i; *serial = t->serial; }
    }
    arch_irq_restore(f);
    return found;
}

/* A field of one line: a space would start the next column and a newline the next process */
static void column(char *to, size_t max, const char *s, bool spaces)
{
    size_t i = 0;
    for (; s[i] && i + 1 < max; i++) {
        unsigned char c = (unsigned char)s[i];
        to[i] = c < 0x20 || c == 0x7f || (c == ' ' && !spaces) ? '?' : (char)c;
    }
    to[i] = 0;
    if (!i && !spaces) strlcpy(to, "-", max);           /* an absent value */
}

/* /proc/procs: a header, then one line per process. The format is an interface (Task Manager, tests): it is
 * specified in docs/kernel/syscall-design.md, change both together. fs/proc.c sizes the buffer from the longest
 * possible line: a longer line needs a larger size there. Only whole lines are ever written. */
int proc_gen_procs(char *b, int max)
{
    const struct proc *viewer = proc_current();             /* an app is listed its own processes only */
    int n = ksnprintf(b, max, "PID SERIAL UID THREADS RUNTIME_MS RSS_KB PRIVATE_KB TABLES_KB SYSCALLS FAULTS WINDOWS SYSTEM "
                              "ESSENTIAL LABEL APP_ID EXE\n");
    PATH_BUF(exe);
    if (!exe) return n;                                     /* the header alone */
    for (int i = 1; i < MAX_TASKS && n < max; i++) {
        int len = 0;
        irq_state_t f = arch_irq_save();        /* the process must not be freed while we read it */
        struct task *t = &tasks[i];
        struct proc *p = t->proc;
        if (p && p->mem && t->state != T_FREE && t->state != T_ZOMBIE && proc_may_see(viewer, t)) {
            /* memory that a process borrows is counted in the line of the one it belongs to, not here as well */
            bool own = !p->mem->owner || p->mem->owner == p->pid;
            unsigned pages = own ? p->mem->mm.pages : 0, kept = own ? p->mem->mm.kept : 0, tables = own ? p->mem->mm.tables : 0;
            char label[sizeof(p->label)], id[sizeof(p->app_id)];
            column(label, sizeof(label), p->label, false);
            column(id, sizeof(id), p->app_id, false);
            column(exe, VPATH_MAX, p->exe, true);
            int windows = win_count_of(i, t->serial);
            len = ksnprintf(b + n, max - n, "%d %u %u %u %u %u %u %u %u %u %d %d %d %s %s %s\n", i, (unsigned)t->serial,
                            (unsigned)t->uid, 1u + t->threads, (unsigned)(task_runtime_all(t) / 1000), (unsigned)(pages * 4),
                            (unsigned)((pages - kept) * 4), (unsigned)(tables * 4), (unsigned)p->syscalls, (unsigned)p->faults, windows,
                            p->is_system, (t->flags & TF_ESSENTIAL) ? 1 : 0, label, id, exe);
        }
        arch_irq_restore(f);
        if (len >= max - n) { b[n] = 0; break; }
        n += len;
    }
    return n < max ? n : max - 1;
}
