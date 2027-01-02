/* proc.h - user processes: one address space per app, entered through system calls only.
 *
 * A process is a kernel task (struct task) with task->proc set. The task's stack is the process's kernel
 * stack: system calls run on it as ordinary kernel code and may sleep. See docs/kernel/syscall-design.md. */
#pragma once
#include "kernel.h"
#include "mm.h"
#include "perm.h"
#include "c3os_syscall.h"
#include "vfs.h"
#include "fdops.h"
#include "shell.h"
#include "signal.h"
#include "restrict.h"
#include "ksync.h"

/* Descriptors. A process's table is in pieces of PROC_FD_CHUNK: the first is part of struct proc, further ones
 * are made when a descriptor in them is first needed, and stay until the process ends. So a slot never moves. */
#define PROC_FD_CHUNK   32
#define PROC_FD_MAX     1024        /* the hard limit (RLIMIT_NOFILE) */
#define PROC_FD_SOFT    256         /* the soft limit a process starts with; it may raise it with prlimit64 */
#define PROC_VMAS   16384       /* most address ranges of a process (a thread's stack and its guard are two) */
#define USER_FRAME_WORDS 34     /* registers of a user thread as the architecture saves them */
#define PROC_KSTACK 16384
/* Threads of one process, the first included: so that one process cannot use up the slots of everybody */
#define PROC_THREADS            512
#define PROC_THREADS_RESTRICTED 8
#define PROC_WIN_CHUNK 8

/* Layout of the user address space (all inside the first gigabyte above USER_BASE: three page-table pages) */
#define USER_BRK_END    (USER_BASE + 0x10000000ull)     /* the program and its brk() heap lie below; one of the
                                                         * low window (mm.h) goes up to USER_LOW_END instead */
#define USER_MMAP_BASE  (USER_BASE + 0x40000000ull)     /* mmap, window surfaces: grows up, to the top */
#define USER_MMAP_END   USER_TOP
#define USER_FONT_BASE  (USER_BASE + 0x38000000ull)     /* the font atlas, read-only, same pages in every process */
#define USER_ATLAS_BASE (USER_BASE + 0x39000000ull)     /* the atlases of the other interface sizes (proc/atlas.c) */
#define USER_SYSPAGE    (USER_BASE + 0x3f000000ull)     /* struct c3_syspage, read-only */
#define USER_STACK_TOP  (USER_BASE + 0x3ff00000ull)
#define USER_STACK_SIZE 0x100000ull                     /* 1 MB reserved, pages appear when touched */

/* A range of user addresses the process may touch. Pages are created on first use (zero filled). */
enum { VMA_ANON = 1, VMA_SHARED };      /* SHARED: pages of someone else */

/* A shared object that can be mapped: its pages appear in a mapping when first touched. A window surface has
 * none (ops NULL): its pages are mapped up front.
 *
 * page(): the page at byte offset 'off' of obj (a multiple of PAGE_SIZE), with one reference (page_alloc or
 * page_ref) already taken for the caller; NULL on failure, with nothing taken. The fault gives that reference
 * to the page table entry, which drops it at unmap, or drops it at once if the range is no longer the same
 * when it is looked up again. It may sleep and read from a file: it is
 * called with neither the kernel lock nor the memory lock, and the range is looked up again afterwards.
 * ref() and unref(): one reference on obj per range; a range that is split takes one more. They are called
 * with the memory lock held, so they must not take it, nor sleep for anything that may need it.
 *
 * page() NULL: the object is mapped whole when the range is made (mm_map() with MM_KEEP) and no page of it is ever
 * made again, so nothing takes one out: madvise(MADV_DONTNEED) of such a range answers -EINVAL, as Linux does for
 * a device's mapping. For pages the mapping holds no reference of (a GPU buffer, the composer's layer buffer): a
 * page mapped again by a fault would be freed at unmap while the object still has it.
 *
 * cached(): the same as page() for a page that needs no work, NULL otherwise; called with the memory lock held,
 * to map the neighbours of a fault with it. May be missing.
 *
 * cow: a private mapping (of a file): its pages are mapped read-only, whatever the range's rights, and the first
 * write to one gives the process a copy of its own. Without it, writes go to the object.
 *
 * Memory accounting: every process that maps such a page counts it in its RSS and in none's PRIVATE_KB; who
 * holds the object's pages when nobody maps them is the object's business. */
struct vma_ops {
    void *(*page)(void *obj, uint64_t off);
    void (*ref)(void *obj);
    void (*unref)(void *obj);
    void *(*cached)(void *obj, uint64_t off);
    bool cow;
    /* Set for a shared mapping that may be written: keep the n pages (at most PAGECACHE_RUN) from 'off' on, which
     * were. Its pages are mapped read-only until written, so that the right to write says which ones were.
     * error(): what writeback() failed with since it was last asked. file(): which file, for fsync(). */
    int (*writeback)(void *obj, uint64_t off, void *const *pages, unsigned n);
    int (*error)(void *obj, uint32_t *seen);
    uint64_t (*file)(void *obj);
};
struct vma {
    uint64_t start, end;
    uint8_t  kind;
    uint16_t prot;                      /* MM_*; 0: nothing may touch it (a guard) */
    const struct vma_ops *ops;          /* VMA_SHARED of an object (also a private view of a file), else NULL */
    void    *obj;
    uint64_t off;                       /* where in obj 'start' is */
    uint32_t seen;                      /* write-back errors of obj that msync() here has told (writeback ops) */
    bool     redo;                      /* a write-back failed: every page present here is written again, as the
                                           mark of what was written may be gone */
};

/* An open file descriptor. Everything a process can read or write implements these four calls, so new
 * kinds (pseudo-terminals, sockets) need no change here: proc_fd_install(p, &my_ops, my_object). */
struct proc;
struct pfd { const struct fdops *ops; void *obj; uint8_t kind; uint32_t flags; };   /* flags: Linux O_* of the open;
                                                    F_SETFL and FIONBIO change O_NONBLOCK (ops->nonblock is told) */
enum { PFD_FREE = 0, PFD_TTY, PFD_FILE, PFD_DIR, PFD_OTHER,
       PFD_PASS };         /* a folder a developer tool only passes through (proc/syscall.c) */
bool proc_folder_share(const struct pfd *f);         /* one more holder of a folder, for fork and vfork */
bool pipe_is(const struct pfd *f);                 /* an end of a pipe: fstat() says it is a FIFO */
long pipe_allocate_error(const struct pfd *f);     /* what fallocate() answers for a descriptor of PFD_OTHER */
/* Named pipes (proc/fifo.c). fifo_open() is what follows VFS_IS_FIFO of vfs_create_or_fifo(), flags as given to
 * open(): it may wait for the other end, takes over the count the VFS made, and answers a descriptor or -errno. */
long  fifo_open(struct proc *p, struct vfs_fifo key, int flags);
bool  fifo_is(const struct pfd *f);
int   fifo_stat(const struct pfd *f, struct vstat *st, uint64_t *ino);    /* fstat(): 0 or -errno */
struct vfs_fifo fifo_key(const struct pfd *f);
/* fchmod(), fchown() or futimens() (one of them at a time) of a descriptor of a named pipe: the call by path, on the
 * name the file has now, with the checks of that call. May ask the user; names may stay held (vfs_names_hold()). */
long  proc_fifo_change(struct proc *p, const struct pfd *f, const struct vfs_attr *a);

/* A window of the process: its pixels are mapped at va */
struct proc_win { int id; struct proc_px { uint64_t va; uint32_t pages; void *px; } map[3];       /* the window's buffers, and one of before a resize */
                  void *drawing; };     /* the back buffer last handed to the program */
/* The table of a process's windows grows by whole pieces that never move, so a thread may look through it while
 * another one opens a window; the pieces go with the process (proc_windows_close) */
struct proc_wins { struct proc_win w[PROC_WIN_CHUNK]; struct proc_wins *next; };

/* A futex wait (proc/futex.c): in a hash bucket while it sleeps */
struct futex_waiter {
    struct futex_waiter *next, **link;      /* link: NULL when it is in no bucket */
    const struct mm *mm;                    /* the key: an address space and an address in it, or NULL and */
    uint64_t uaddr;                         /* the kernel's address of a word of a shared object */
    void    *page;                          /* that word's page, held so that the key stays its own; else NULL */
    uint32_t bitset;
    sem_t    wake;
};

/* What a thread of a process has of its own; everything else is the process's and shared. The first thread's
 * is part of struct proc. It outlives the thread until the task is collected, so that what a thread held while
 * it was ended (a descriptor, a page, a place in a futex bucket) is given back. */
/* What a thread has asked of the scheduler. It is kept and reported, not acted on (proc/sched_calls.c). */
struct usched {
    uint8_t policy;                     /* SCHED_OTHER (0), SCHED_BATCH or SCHED_IDLE of Linux */
    int8_t  nice;                       /* -20 to 19 */
    bool    reset_on_fork;              /* a thread or process it makes starts with the defaults */
    uint32_t cores;                     /* affinity: one bit per core, 0: every core */
};

struct uthread {
    struct uthread *next;               /* the process's list; changed with interrupts masked */
    struct task *task;
    uint64_t tls;                       /* thread pointer (TPIDR_EL0, FS base) */
    uint64_t kstack_top;                /* where this thread's traps start on its kernel stack, on an architecture
                                           that has to say so (amd64: TSS.rsp0) */
    void    *fpstate;                   /* FP/SIMD registers while the thread is not on a core */
    uint64_t clear_tid;                 /* zeroed and woken when the thread exits (set_tid_address) */
    bool     exiting;                   /* it runs no program code again; set before clear_tid is zeroed */
    uint64_t set_tid;                   /* fork() child: its tid is written here before it runs (CLONE_CHILD_SETTID) */
    uint64_t robust_list;               /* set_robust_list */
    struct usig sig;                    /* mask, pending signals, alternate stack (signal.h) */
    struct pfd held;                    /* the descriptor a system call of this thread is working on */
    void    *pinned;                    /* pages it holds a reference on (user_pin), */
    unsigned npinned;                   /* and how many */
    struct futex_waiter futex;
    struct usched sched;
    struct vfork_wait *vfork;           /* the vfork() this thread sleeps in (proc/execve.c) */
    void    *stack;                     /* kernel stack of a further thread (NULL: the task's own) */
    uint64_t frame[USER_FRAME_WORDS];   /* the registers a further thread starts with */
};

/* The memory of a process: what goes with its address space. Its own struct, so that two processes can use one
 * (a vfork child runs in its parent's until it loads a program) and a new one can be filled beside an old one
 * (execve). The last user destroys it (pmem_put). */
struct pmem {
    struct mm  mm;                      /* page tables, ASID and the page counters */
    struct rmutex lock;                 /* vmas, page tables, brk, window mappings: see proc_mm_lock() */
    struct vma *vmas;                   /* sorted by address, none overlapping */
    int        nvmas, vma_cap;
    uint64_t   brk_start, brk;
    uint64_t   image_start, image_end;  /* the program's segments lie in [image_start, image_end) */
    uint64_t   args, args_bytes;        /* where the argument strings were put (/proc/self/cmdline) */
    uint32_t   mem_max;                 /* most pages it may have mapped (mm.pages, shared included), 0 = no limit */
    uint32_t   refs;                    /* processes that use it */
    bool       written;                 /* has had a shared mapping that may be written: others write its pages
                                           back (proc_writeback_all), so the lock is always taken */
    struct pmem *next_written;          /* all such memories (pmem_set_written), until written back for good */
    uint32_t   written_serial;          /* rises with each that is added */
    int        owner;                   /* pid of the one it was made for, whose /proc/procs line counts its pages;
                                           0: that one is gone */
    struct pgfile *loading[2];          /* the loader's references on the program and its dynamic linker while it
                                           works, here so that a kill in the middle gives them back */
};

struct proc {
    struct pmem *mem;
    struct uthread first;               /* the first thread; the others follow in the list */
    uint32_t   exit_code;               /* exit_group() from another thread than the first */
    bool       leaving;                 /* proc_destroy() has begun */
    struct proc_sig *sig;               /* handlers and pending signals (signal.h), NULL: none asked for */
    struct rmutex pos_lock;             /* threads: one read or write of a file at a time, as its position is one */
    struct pfd fds[PROC_FD_CHUNK];      /* the descriptor table: proc_slot() */
    struct pfd *more_fds[PROC_FD_MAX / PROC_FD_CHUNK - 1];
    uint16_t   fd_slots;                /* descriptors there is room for now: a multiple of PROC_FD_CHUNK */
    uint16_t   fd_limit, fd_hard;       /* a new descriptor is below fd_limit; fd_limit at most fd_hard */
    struct proc_wins wins;              /* its windows: the first few; more are added as they are opened */
    int        over_win;                /* the starter's window this process may put one of its own over, 0: none */
    int        pid;                     /* id of the task */
    bool       gone;                    /* arch_proc_gone() ran: its address space is never loaded again */
    uint8_t    restrict_level;          /* PROC_* of restrict.h; set once, then never changed. Of the process,
                                           so that it holds for every thread of it */
    uint8_t    deny;                    /* PROC_NO_* of restrict.h: rights it was started without; never changes */
    bool       no_gpu;                  /* C3_drop_gpu: no /dev/gpu0 and no GPU mapping. Only ever set, and inherited
                                           by fork(), vfork(), execve() and C3_spawn. Not part of deny, which would
                                           put the process under the table of allowed calls */
    struct confine *confine;            /* PROC_SERVER: the folders left to it (proc/confine.c) */
    /* identity: set by the loader from where the program was loaded, never by the program */
    char       app_id[32];
    bool       outside_loader;          /* of the system image, running a dynamic linker from outside it: no standing */
    bool       is_system;               /* a system program: of the system image, or a signed update of one */
    uint32_t   update_version;          /* the updated copy that runs (proc/sysupdate.c), 0: the factory one */
    uint32_t   started_ms;              /* when the program was loaded */
    bool       hw_fault;                /* a fault of the processor that no handler took ended it */
    bool       helper;                  /* a helper of an installed app, from its libexec/ (docs/packages/helpers.md) */
    bool       app_task;                /* the loader's input: proc_start.app_task, for the program being loaded */
    bool       developer;               /* the developer mark: proc_is_developer(), docs/security/developer-mark.md */
    bool       composer;                /* the GPU composer's role (docs/graphics/gpu-compositor.md, "Who may compose"). Set
                                           at the start from proc_start.composer; vfork(), fork() and execve()
                                           do not pass it on */
    bool       of_caller;               /* the loader's input: app_id and manifest are set and stay (proc_take_identity) */
    uint16_t   uid, gid;                /* the loader's input: whose program it is (USER, HOME, AT_UID) */
    uint8_t    code;                    /* CODE_*: what it may make executable */
    const uint8_t *manifest;            /* the app's manifest (ELF note "c3os", type 1), or NULL */
    uint16_t   manifest_len;
    bool       manifest_owned;          /* manifest is this process's memory, not a part of the system image */
    void      *sandbox;                 /* for the sandbox (perm.h) */
    char       exe[VPATH_MAX];
    char       label[16];               /* name given by whoever started it (a service instance), or empty */
    bool       no_window;               /* see struct proc_start */
    uint8_t    refused;                 /* why the last proc_fault() gave no page: 0 or REFUSED_* */
    struct vfork_wait *lender;          /* a vfork() child on borrowed memory: who sleeps until it lets go */
    struct exec_image *next_image;      /* execve(): loaded, to be switched to by the first thread */
    /* architecture state */
    uint64_t   kctx[13];                /* kernel context to return to when the process ends (user_run) */
    uint8_t    log_used;                /* C3_log rate limit: lines of the burst in use, */
    uint16_t   log_dropped;             /* lines refused since the last one that got through, */
    uint32_t   log_tick;                /* and the time (ticks) up to which the refill is accounted */
    uint64_t   syscalls;                /* statistics */
    uint64_t   faults;
};

/* Does this process carry the developer mark (docs/security/developer-mark.md)? The one question to ask about it. Only the
 * process layer sets it, when a program is loaded and before perm_proc_start(). false for NULL (a kernel task). */
static inline bool proc_is_developer(const struct proc *p) { return p && p->developer; }

/* How many children p may have at once. An installed app keeps the small number: it bounds what it can multiply. */
static inline int proc_child_limit(const struct proc *p)
{
    return p->is_system || p->developer ? C3_SPAWN_CHILDREN_MANY : C3_SPAWN_CHILDREN;
}

/* The same mark on a kernel task, for the shell (proc/devmark.c).
 * task_developer_session(): the calling task is the shell of an interactive terminal or SSH session: it gets the
 * mark if its user is not root and has the Developer switch on, and loses it otherwise.
 * task_developer(): does the caller hold it? In a process the answer is that of the process; a kernel task holds
 * it only while it is still the user it was given for. */
void task_developer_session(void);
bool task_developer(void);

/* The variables a marked program starts with, besides what its parent gives it (proc/devenv.c): how many there
 * are in out->var. home is "" for a home folder of "/". */
#define DEVENV_VARS 6
struct devenv {
    const char *var[DEVENV_VARS];
    char text[DEVENV_VARS][88];
};
int devenv_vars(const char *home, char *const *given, struct devenv *out);

bool proc_owns_win(struct proc *p, int id);        /* is `id` a window of this process? (proc/sys_c3.c) */
bool proc_has_window(const struct proc *p);        /* has it opened one and not closed it? */
void proc_windows_close(struct proc *p);           /* close them all (exec) */
void proc_windows_free(struct proc *p);            /* give back the added pieces of the table: the process ends */
static inline struct proc *proc_current(void) { return (struct proc *)current_task->proc; }
static inline struct uthread *uthread_current(void) { return (struct uthread *)current_task->thread; }
/* Is the caller the only thread of its process? Only it could make another, so this holds until it does. */
static inline bool proc_alone(void) { return !current_task->threads && !(current_task->flags & TF_THREAD); }
/* The same for a call that wants one thread: threads that are only being collected, as after pthread_join(), are
 * waited for. False at once while another thread can still run the program. */
bool  proc_wait_alone(struct proc *p);
/* Lock order: a process's memory lock, then the VFS "names" lock (vfs_names_hold()), then the file system lock.
 * So user memory is never touched while names is held: every access may take the memory lock, and whoever holds
 * that may be waiting for names (a fault or a write-back of a mapped file). A call that resolved a path from a
 * folder descriptor therefore calls vfs_names_release() once the path has been used, before it answers. */
/* Order: the memory lock, then the VFS lock (a fault reads a file, and a write-back writes one, with the memory
 * lock held). Nobody who holds the VFS lock touches user memory or takes a memory lock.
 *
 * A process with one thread and memory of its own takes no lock and pays nothing. Pass the answer of the lock to the unlock. */
/* May somebody else change the memory while the caller uses it: another thread, or another process on it? */
static inline bool proc_mem_shared(const struct proc *p) { return !proc_alone() || p->mem->refs > 1 || p->mem->written; }
static inline bool proc_mm_lock(struct proc *p)
{
    if (!proc_mem_shared(p)) return false;
    rmutex_lock(&p->mem->lock);
    return true;
}
static inline void proc_mm_unlock(struct proc *p, bool locked) { if (locked) rmutex_unlock(&p->mem->lock); }

/* Was this process started without the network (C3_SPAWN_NO_NET, docs/packages/helpers.md)? For the socket layer: it must
 * refuse such a process every socket family that leaves the machine. Local sockets stay open to it. */
static inline bool proc_no_net(const struct proc *p) { return (p->deny & PROC_NO_NET) != 0; }

/* ---- code that is not a program file's ----
 * Who may make memory executable, decided here for mmap(), mprotect() and the loader. No memory is ever both
 * writable and executable, except anonymous memory of a process with CODE_JIT. A process of an installed package
 * (CODE_PACKAGE: its program lies under /data/apps) may besides run only what a file holds that root owns, nobody
 * else may write and that lies among the installed code (vfs_code_path(): an app may run as root, and what it
 * writes is then root's too): nothing it generated or wrote itself, unless it has CODE_JIT and uses anonymous memory.
 * Other programs, a user's own included, are only held to the first rule. */
#define CODE_PACKAGE 1
#define CODE_JIT     2          /* the sandbox said yes when the program started (perm_jit_allowed) */
/* PROT_* of mmap() and mprotect() asks for writable and executable at once, and p may not have that */
static inline bool code_refused(const struct proc *p, uint64_t prot) { return (prot & 6) == 6 && !(p->code & CODE_JIT); }
/* May p execute memory it filled itself? */
static inline bool code_may_generate(const struct proc *p) { return !(p->code & CODE_PACKAGE) || (p->code & CODE_JIT); }
/* May a package's process run what this file holds? And it must be in a place of installed code. */
static inline bool code_trusted_file(const struct vstat *st) { return !st->uid && !(st->mode & 022); }

/* Is the file at path, and every folder above it, root's with nobody else allowed to write it, and no link on the
 * way? (proc/exec.c) */
bool proc_file_is_roots(const char *path);

/* Who may be told of whom (docs/security/sandbox-design.md, "What an app sees of other processes"). Confined: the code of
 * a package, so an installed app, its helpers and its background tasks, and a system program that runs an outside
 * dynamic linker. System programs, programs run by their path
 * from anywhere else and kernel tasks are not. */
static inline bool proc_confined(const struct proc *p)
{
    return p && !p->is_system && (p->developer || p->outside_loader || !strncmp(p->exe, "/data/apps/", 11));
}

/* May `viewer`, the calling process (NULL: a kernel task), be told of task `t`? A confined process learns of its
 * own app's processes only, those of the same user. One with the developer mark learns of itself and what
 * descends from it (docs/security/developer-mark.md). The caller keeps t's process alive (arch_irq_save()). */
static inline bool proc_may_see(const struct proc *viewer, const struct task *t)
{
    if (proc_is_developer(viewer)) return task_descends(task_home(t), viewer->first.task);
    if (!proc_confined(viewer)) return true;
    const struct proc *p = (const struct proc *)t->proc;
    return proc_confined(p) && t->uid == current_task->uid && !strcmp(p->app_id, viewer->app_id);
}

/* ---- life cycle (proc/proc.c, proc/exec.c) ---- */
int   proc_exec(const char *name_or_path, int argc, char **argv);   /* turn the calling task into a process and run it;
                                                                       returns its exit code, or a negative errno */
/* What a kernel caller (a service manager, the shell) may set for a new process. Everything is optional: a
 * zeroed structure with uid = gid = -1 starts the process exactly as proc_exec() does. The identity (app_id,
 * is_system) is never set here: it follows from where the program is loaded. */
#define PROC_ARGS_MAX   256         /* arguments of a program; more is -E2BIG, never a silent cut */
#define PROC_ARGS_BYTES 65536       /* their text in bytes, terminators included (16 pages of the new stack) */
#define PROC_ENV_MAX    128         /* environment strings the loader takes (C3_spawn gives at most C3_SPAWN_ENVC) */
#define PROC_ENV_BYTES  32768       /* and their text */
#define PROC_START_ENV 4
/* The descriptors a new process starts with, instead of the terminal on 0, 1 and 2 (C3_spawn). Each object in
 * the list was referenced once for the new process (fdops.ref); proc_handover_release() gives that back. */
struct proc_handover {
    int count;
    struct { struct pfd pfd; int fd; } item[C3_SPAWN_FDS];
};
void proc_handover_release(struct proc_handover *h);
struct proc_start {
    const char *stdio[3];               /* files in place of the terminal for fds 0, 1, 2 (NULL: the terminal). 0 is
                                           opened for reading; 1 and 2 are created if missing and appended to; the
                                           same path for 1 and 2 is one open file. Opened as the process's user */
    const char *env[PROC_START_ENV];    /* extra "NAME=value" strings (each under 256 bytes), NULL ends the list */
    const char *cwd;                    /* working directory, NULL: the caller's */
    int         uid, gid;               /* -1: the caller's. Only root may start a process as another user. A uid
                                           needs its gid: uid without gid is refused (-EINVAL) */
    const char *label;                  /* up to 15 characters of a-z, 0-9 and '-', or NULL: kept in proc->label */
    uint32_t    mem_max;                /* limit in pages (pmem.mem_max), 0 = none */
    char      **envp;                   /* NULL, or a NULL-ended environment (at most C3_SPAWN_ENVC): it may replace
                                           PATH; USER, HOME, C3_APPDATA and XDG_CACHE_HOME in it are
                                           ignored */
    struct proc_handover *fds;          /* NULL: the terminal on 0, 1 and 2. Else exactly these, and 0 to 2 that
                                           are not listed read as empty and discard output */
    bool        child;                  /* the new process is a child the caller can wait4() for */
    int         group;                  /* struct c3_spawn's group */
    int         over_win;               /* proc->over_win: the caller has checked that it is its own window */
    uint8_t     restrict_level;         /* proc_restrict() before its first instruction: no sandbox record and no
                                           data folder for a restricted process */
    uint8_t     deny;                   /* PROC_NO_*: the rights mask from the first instruction on */
    bool        no_gpu;                 /* the caller gave the GPU up (C3_drop_gpu): so has this process */
    bool        helper;                 /* the caller is that app: load a helper of its package. Without this a
                                           program under an app's libexec/ is refused (-EACCES) */
    bool        no_window;              /* a background task: it and what it starts cannot open a window */
    bool        composer;               /* set by gpudesktop only, after it has checked the package: the new process
                                           is the GPU composer. No system call fills this in */
    bool        app_task;               /* set by the service manager only, never inherited: the program of a task of
                                           an app, which runs as that app although it is not its app.elf */
    /* a helper of a library (set by proc_may_start): the app it runs as and that app's manifest, both the
     * caller's and copied before the caller can go; NULL: the identity follows from the path */
    const char    *as_app;
    const uint8_t *as_manifest;
    uint16_t       as_manifest_len;
};
/* proc_exec() with those settings. The calling task keeps the user and the working directory it was given:
 * it exists to run this one process. */
int   proc_exec_start(const char *name_or_path, int argc, char **argv, const struct proc_start *st);
/* Start a process in a new task and return at once: its pid (and *serial, to name exactly this task in
 * task_alive() and task_wait()), or a negative errno (-ENOENT no such program, -E2BIG arguments over the limits
 * of proc_exec_start(), -EAGAIN no task free). argv[0] is the program's name for itself; everything is copied.
 * st may be NULL. tty is the terminal of the new task (NULL: none). On success the references in st->fds belong
 * to the new task; on failure they are still the caller's. How the process ended is in the task's exit record
 * (include/kernel.h); a start that fails later ends the task with the reason EXIT_NOSTART and the errno as its
 * code. */
int   proc_spawn(const char *name_or_path, int argc, char **argv, const struct proc_start *st, struct tty *tty,
                 uint32_t *serial);
void  proc_exit(int code) __attribute__((noreturn));                /* end the calling process (from a system call) */
void  proc_destroy(struct task *t);                                 /* release everything; t is not running user code */
/* Who a process that p starts counts against (struct task, maker), and whether it may be started now. p: the
 * calling process, NULL for the kernel. With interrupts masked, in one section with task_create(). */
uint32_t proc_maker_of(const struct proc *p);
bool  proc_may_make(const struct proc *p, uint32_t maker);
int   proc_find_app(const char *app_id, uint32_t *serial);          /* a running process of that app: its pid, and the serial that
                                                                       names it for task_kill_serial(); -1: none */
/* Load the program at `path` (absolute, or /system/apps/<name>) into p, whose p->mem is new and empty (pmem_new,
 * proc_mem_set; mem_max set by the caller):
 * the program and its dynamic linker, stack, system page and fonts, and who p is now (exe, app_id, is_system,
 * manifest). argv and envp are NULL-ended and in kernel memory; PATH, USER, HOME, C3_APPDATA and XDG_CACHE_HOME are set
 * here.
 * Gives where to start and with which stack. 0 or -errno (-E2BIG: over PROC_ARGS_* or PROC_ENV_*, never cut);
 * after an error p holds part of it and is to be destroyed. p need not be the process of any task: its uid,
 * gid, mem, restrict_level, deny and app_task are what counts. Files are opened by the calling task, which
 * therefore has to be of the same user. Not done here: whether the caller may start it, descriptors, signals, restrictions, the sandbox. */
/* A helper of a library: p, not loaded yet, is given st->as_app and a copy of its manifest. false: no memory */
bool  proc_take_identity(struct proc *p, const struct proc_start *st);
int   exec_load(struct proc *p, const char *path, int argc, char **argv, char **envp, uint64_t *pc, uint64_t *sp);
bool  proc_folders_trusted(const char *abs);       /* is every folder above abs root's and nobody else's to write? */
long  proc_may_execute(const char *path);           /* the x bit, for the calling task's user: 0 or -errno */
bool  proc_resolve(const char *name, char *path, int max);          /* is `name` a program? gives its path */
/* A system app this start leaves out, as if the image did not have it: the installer on an installed disk */
bool  proc_app_absent(const char *name);
struct pkg_cmd { struct cmd cmd; struct { char name[32]; } h; };    /* cmd.name points to h.name: do not copy it */
bool  proc_cmd_lookup(const char *name, struct pkg_cmd *out);       /* a program (ELF) as a runnable command */
/* Is `name` (no path) an app of which one instance per user runs: a program, not a shell command, whose manifest
 * does not have SBX_FLAG_MULTI_INSTANCE? Does not read a file. */
bool  proc_single_instance(const char *name);
/* Is word[0 .. len-1] the program of an installed package, "/data/apps/<id>/app.elf"? Gives the id its processes
 * carry and whether one instance runs at a time. The path is what no shell command can stand in for. */
bool  proc_package_program(const char *word, size_t len, char id[32], bool *single);

/* ---- vfork() and execve() (proc/execve.c; docs/kernel/processes-and-threads.md) ---- */
#define VFORK_FLAGS (0x100 | 0x4000 | 17)                  /* CLONE_VM | CLONE_VFORK | SIGCHLD */
long  proc_vfork(struct proc *p, const uint64_t *frame, uint64_t sp);   /* clone(CLONE_VM | CLONE_VFORK | SIGCHLD);
                                                                           sp: the child's stack, 0: the caller's */
long  proc_fork(struct proc *p, const uint64_t *frame, uint64_t sp, uint64_t set_tid, uint64_t clear_tid); /* fork() */
bool  proc_exec_switch(struct proc *p, uint64_t *pc, uint64_t *sp); /* first thread, out of user_run(): take the image
                                                                       execve() left; false: there is none */
void  proc_exec_discard(struct proc *p);                    /* the process ends with an image not taken */
void  proc_vfork_done(struct proc *p);                      /* p no longer uses borrowed memory: wake the lender */
void  proc_vfork_forget(struct uthread *u);                 /* u is over while it slept in vfork() */

/* ---- starting programs (proc/spawn.c), for C3_spawn and execve ---- */
/* May p start the program at path? A system app: any but a helper. An app: a helper of its own package, which
 * sets st->helper and keeps st->mem_max within p's. 0, -EPERM or -EACCES. */
long  proc_may_start(const struct proc *p, const char *path, struct proc_start *st);
/* A NULL-ended list of strings at ulist into out[max + 1] and text[cap]: their count, or -errno (-E2BIG) */
long  proc_copy_strings(struct proc *p, uint64_t ulist, char **out, int max, char *text, size_t cap);

/* ---- /proc/self/maps, /proc/self/cmdline and /proc/self/exe (proc/maps.c) ---- */
enum { SELF_NONE, SELF_MAPS, SELF_CMDLINE, SELF_EXE };     /* SELF_EXE: the program's file, opened in proc/syscall.c */
int   self_path(const struct proc *p, uint64_t upath);      /* which of p's own files openat() of this path asks for */
long  self_open(struct proc *p, int what, int flags);       /* a descriptor that reads it, or -errno */

/* ---- scheduling calls (proc/sched_calls.c) ---- */
struct usched sched_inherit(struct usched s);       /* what a new thread or a vfork() child of a thread with s gets */

/* ---- user memory (proc/umem.c): the only way the kernel touches memory of a process ---- */
int   copy_from_user(struct proc *p, void *dst, uint64_t uaddr, size_t n);          /* 0 or -EFAULT */
int   copy_to_user(struct proc *p, uint64_t uaddr, const void *src, size_t n);
int   clear_user(struct proc *p, uint64_t uaddr, size_t n);
long  strncpy_from_user(struct proc *p, char *dst, uint64_t uaddr, size_t max);     /* length, -EFAULT, -ENAMETOOLONG */
void *user_page(struct proc *p, uint64_t uaddr, bool write);        /* kernel address of that byte's page (faulted in), or NULL */
/* With proc_mm_lock() held, after user_page_held(): a further page, without giving the lock up (so never one of
 * a shared object that is not mapped yet) */
void *user_page_next(struct proc *p, uint64_t uaddr, bool write);
bool  proc_fault(struct proc *p, uint64_t addr, bool write, bool exec);             /* page fault: true if resolved */
enum { REFUSED_OWN_LIMIT = 1, REFUSED_POOL };       /* proc->refused: the limit of its memory, or the page pool is short */
void  proc_fault_fatal(struct proc *p, uint64_t addr);/* the trap handler: proc_fault() failed and the process ends now */
/* A reference on the page(s) at an address user_page() gave, for a system call that sleeps while it uses
 * them: another thread may unmap them meanwhile. One run at a time per thread; false: too many references. */
bool  user_pin(void *page, unsigned npages);
void  user_unpin(void);
bool  vma_any_wx(struct proc *p);              /* is some of it writable and executable? */
/* Memory as a whole. A new one is empty, with one reference; NULL: no memory, or no ASID left (there are more
 * than the processes there can be use, so that does not happen). proc_mem_set() makes p use m from now on, and
 * switches to it at once if p is running; the reference on the old one stays the caller's to give back. */
struct pmem *pmem_new(int owner);
void  pmem_get(struct pmem *m);
void  pmem_put(struct pmem *m);
/* fork(): a new memory with p's ranges and pages, private pages shared until one side writes (mm_fork); window
 * surfaces are left out. NULL: no memory for it (nothing of p has changed that matters). */
struct pmem *pmem_fork(struct proc *p, int owner);
void  proc_mem_set(struct proc *p, struct pmem *m);
/* Address ranges. All of these with proc_mm_lock() held; a pointer into the table lasts until the next change. */
struct vma *vma_add(struct proc *p, uint64_t start, uint64_t end, int kind, int prot);
struct vma *vma_find(struct proc *p, uint64_t addr);
bool  vma_overlaps(struct proc *p, uint64_t start, uint64_t end);
int   vma_remove(struct proc *p, uint64_t start, uint64_t end);     /* unmaps the pages too; 0 or -ENOMEM */
/* msync(): write back what shared mappings of [start, end) have written. 0, -ENOMEM, or the file system's error,
 * told once to each mapping. Takes the memory lock itself, and gives it up between runs of pages. */
int   vma_sync(struct proc *p, uint64_t start, uint64_t end);
/* Write back what every process's shared mappings have written, of the file `ino` or (0) of all. Takes each
 * memory in turn: the caller holds none. */
/* m gets a shared mapping that may be written: proc_writeback_all() knows it from here on */
void pmem_set_written(struct pmem *m);
void  proc_writeback_all(uint64_t ino);
/* The same for the file of one VFS descriptor, before its bytes are taken from the disk (vfs_copy()).
 * With no lock of the VFS held. */
void  proc_writeback_file(int kfd);
int   vma_discard(struct proc *p, uint64_t start, uint64_t end);    /* the pages go and the ranges stay: the next
                                                                      touch finds zeros, or the file's or the
                                                                      object's page again. 0, or -ENOMEM where
                                                                      there is no range (the rest is done) */
int   vma_protect(struct proc *p, uint64_t start, uint64_t end, int prot);  /* not of a window surface; -EACCES
                                                                               for writing a MM_NOWRITE range */
/* Map [start, end) of a shared object from offset off on; takes over one reference on obj when it succeeds.
 * Whether the range may ever be writable is decided here: with MM_NOWRITE in prot it may not (an object that
 * is sealed against writes, a file opened for reading), and mprotect() then answers -EACCES. */
bool  vma_add_object(struct proc *p, uint64_t start, uint64_t end, int prot, const struct vma_ops *ops, void *obj,
                     uint64_t off);
/* user_page() that leaves proc_mm_lock() held, so that the page stays: pass *locked to proc_mm_unlock().
 * NULL: no such byte, and no lock is held. */
void *user_page_held(struct proc *p, uint64_t uaddr, bool write, bool *locked);
uint64_t proc_mmap_find(struct proc *p, uint64_t len);              /* a free range of the mmap area, or 0 */
/* Where a new mapping of mmap() goes: the hint, what MAP_FIXED or MAP_FIXED_NOREPLACE ask (FIXED unmaps what
 * was there), or a free range. The address, or -errno. With the memory lock. */
long  proc_mmap_place(struct proc *p, uint64_t hint, uint64_t len, uint64_t flags);

/* A private view of a cached file from offset off on (proc/filemap.c): as vma_add_object(), and it takes over one
 * reference on the file when it succeeds */
struct pgfile;
struct pgfile *vma_file(const struct vma *v);       /* the cached file a range shows, or NULL */
bool  vma_add_file(struct proc *p, uint64_t start, uint64_t end, int prot, struct pgfile *file, uint64_t off);
/* mmap() of an open file of the VFS (proc/filemap.c): the address or -errno. len is in whole pages. */
/* may_write: the descriptor is open for writing and does not only append */
long  filemap_mmap(struct proc *p, const uint64_t *a, uint64_t len, int kfd, bool may_write);

/* ---- file descriptors ---- */
/* The driver's operations and object of fd when it is an open device file (proc/syscall.c) */
bool  proc_devfile(struct proc *p, int fd, const struct fdops **ops, void **obj);
/* The slot of descriptor fd, which is below p->fd_slots */
static inline struct pfd *proc_slot(const struct proc *p, int fd)
{
    if (fd < PROC_FD_CHUNK) return (struct pfd *)&p->fds[fd];
    return &p->more_fds[fd / PROC_FD_CHUNK - 1][fd % PROC_FD_CHUNK];
}
/* Is fd, any number, an open descriptor? */
static inline bool proc_fd_used(const struct proc *p, int fd)
{
    return fd >= 0 && fd < p->fd_slots && proc_slot(p, fd)->kind != PFD_FREE;
}
bool  proc_fd_reserve(struct proc *p, int fd);      /* room for a slot fd (below PROC_FD_MAX); false: no memory */
int   proc_fd_install(struct proc *p, const struct fdops *ops, void *obj);          /* fd or -EMFILE */
int   proc_fd_dup(struct proc *p, const struct pfd *f, int lowest);  /* f in the lowest free slot; fd or -EMFILE */
/* The descriptor, or NULL. In a process with several threads the answer is a copy that this thread holds
 * until its next proc_fd() or the end of the system call, so that another thread's close() cannot close the
 * object under it: change the table through p->fds[fd], not through the answer. */
struct pfd *proc_fd(struct proc *p, int fd);
void  proc_fd_release(struct proc *p, struct uthread *u);          /* give back what u holds */
void  proc_fd_set(struct proc *p, int fd, const struct pfd *f);     /* dup3: the slot takes f's object */
void  proc_fds_start(struct proc *p, const struct proc_handover *h);    /* the loader: the table of a new process
                                                                           that was given its descriptors */
void  proc_fd_set_file(struct proc *p, int fd, int kfd, uint32_t flags);  /* the loader: fd becomes an open file */
/* fstat() of a PFD_PASS descriptor: what may be told about a folder passed through. 0 or an error. */
long  proc_passed_stat(const struct pfd *f, struct vstat *st, uint64_t *ino);
/* utimensat() with the two times already in the kernel; upath 0: the file dirfd has open (proc/syscall.c) */
long  proc_utimens(struct proc *p, int dirfd, uint64_t upath, struct vfs_time atime, struct vfs_time mtime, int flags);
long  proc_fd_install_readonly(struct proc *p, int kfd);   /* a read-only open file of the VFS: its descriptor, closed on exec, or -errno */
void  proc_fd_close(struct proc *p, int fd);                        /* the object is closed with its last descriptor */
/* A reference that travels (fdops.ref) becomes p's: its descriptor, or -EMFILE with the reference given up */
int   proc_fd_receive(struct proc *p, const struct pfd *f, bool cloexec);       /* proc/sockmsg.c */
/* A regular file of the file system open for reading only, and its position back to the start (proc/syscall.c) */
bool  proc_fd_plain_readonly(const struct pfd *f);
void  proc_fd_rewind(const struct pfd *f);
int   proc_fd_file_path(const struct pfd *f, char *out);     /* where an open file of the VFS is now (VPATH_MAX bytes): 0 or -1 */
long  proc_fd_install_given(struct proc *p, int kfd);        /* read and write, closed on exec, marked PFD_GIVEN */
int   proc_fd_ino(const struct pfd *f, uint64_t *ino);       /* the number of an open file of the VFS: 0 or -1 */
long  proc_fd_sync(const struct pfd *f);                     /* fsync(): 0 or -errno */
long  proc_fd_chmod(const struct pfd *f, uint16_t mode);     /* fchmod() by the kernel, on a given file too */
void  filepick_proc_exit(struct proc *p);                    /* proc/sys_filepick.c: removes what was not committed */
void  filepick_fd_closed(struct proc *p, const struct pfd *f); /* the last descriptor of a PFD_GIVEN file went */
void  proc_app_label(const char *id, char name[32]);        /* the name the user knows an app by (proc/sys_handoff.c) */
/* For a process about to restrict itself. false, and nothing changed: it holds a descriptor it may not keep (a
 * folder, a file open for writing, a device file, a socket, a pseudo-terminal, a mixer, a recording stream).
 * true: every descriptor of its terminal now reads as empty and discards what is written. */
bool  proc_fds_seal(struct proc *p);
bool  proc_fds_confine(struct proc *p);                             /* what C3_sbx_confine leaves open */

/* ---- system calls (proc/syscall.c) ----
 * Numbers below 0x1000 are Linux's (arm64 "generic" table, on every architecture); MeoOS calls start at
 * 0x1000 (include/c3os_syscall.h). A handler gets the six argument registers and returns a value or -errno.
 * Any file can add calls:   SYSCALL(SYS_getpid, PERM_NONE, sys_getpid);
 * A handler that needs every register of the caller is added with SYSCALL_FRAME(): its 'a' is then the whole
 * trap frame. Only a trap has one, so such a call cannot be made inside another (syscall_call()). A handler
 * added with SYSCALL() must not read past a[5].                                                             */
#define SYSENT_FRAME    1           /* struct sysent flags: the handler reads the caller's trap frame */
struct sysent { uint16_t nr; uint8_t perm, flags; long (*fn)(struct proc *p, const uint64_t *a); };
#define SYSENT_SECTION  __attribute__((used, section(".syscalls")))
#define SYSCALL(number, permission, handler) \
    static const struct sysent sysent_##number SYSENT_SECTION = { number, permission, 0, handler }
#define SYSCALL_FRAME(number, permission, handler) \
    static const struct sysent sysent_##number SYSENT_SECTION = { number, permission, SYSENT_FRAME, handler }
long  syscall_dispatch(struct proc *p, uint64_t nr, const uint64_t *frame);    /* a trap: the caller's registers */
long  syscall_call(struct proc *p, uint64_t nr, const uint64_t *args);         /* inside another: six arguments */
uint64_t proc_clock_us(uint64_t id);        /* clock_gettime() in microseconds */
/* ppoll() with the timeout in milliseconds (negative: none), as poll() of x86-64 has it (proc/poll.c) */
long  proc_poll(struct proc *p, uint64_t uset, uint64_t n, int timeout_ms);
/* select(): a = { n, readfds, writefds, exceptfds } of the program; tv: { seconds, microseconds }, NULL: no limit */
long  proc_select(struct proc *p, const uint64_t *a, const int64_t *tv);
void  syscall_init(void);
/* May p (NULL: the kernel) take more of the page pool? False once only its floor is left (include/page.h). */
bool  proc_spare(const struct proc *p);

/* Restriction of a process (proc/restrict.c, proc/sys_restrict.c). proc_restrict() restricts an unrestricted
 * process; false: it has another level already, which stays. */
bool  proc_restrict(struct proc *p, int level);
/* May p, restricted or masked, make this call? */
static inline bool proc_restricted_allows(const struct proc *p, uint64_t nr, const uint64_t *args)
{
    return restrict_allows(p->restrict_level, p->deny, nr, args);
}

/* The folders of a confined process (proc/confine.c): may it use the resolved path abs (no "." or "..", no link on
 * the way), and does a rename stay within one folder that may be written to? */
bool  confine_allows(const struct proc *p, const char *abs, bool write);
bool  confine_same_root(const struct proc *p, const char *a, const char *b);
/* A name that starts with a dot is not there for a confined process: it is left out of what it reads of a folder. */
static inline bool confine_hides(const struct proc *p, const char *name)
{
    return p->restrict_level == PROC_SERVER && name[0] == '.';
}

/* ioctl(FICLONE) on the open file out_kfd (proc/copyrange.c) */
long  proc_clone_file(struct proc *p, int out_kfd, int in_fd);
/* How the last name of a path is taken (docs/system/links-design.md). 0: a link there is followed, the name exists. */
enum {
    PATH_NOFOLLOW   = 1,    /* a link as the last name is meant itself; with a "/" after it, its target */
    PATH_CREATE     = 2,    /* it may be missing; through a followed dangling link, the target is what is made */
    PATH_MKDIR      = 4,    /* a folder that is to be made */
    PATH_AS_WRITTEN = 8,    /* nothing is followed anywhere: a link in the path makes the call fail */
    PATH_NAME       = 16,   /* the entry is removed or moved: a link is never followed, "x/" has to be a folder */
    PATH_NO_LINKS   = 32,   /* a link that would be followed: ELOOP (openat2) */
};
/* The two ids of a chown call: -1 keeps one (-1 in uid or gid); otherwise 0..65534, anything else is EINVAL. */
long  proc_owner_ids(uint64_t uid_arg, uint64_t gid_arg, int *uid, int *gid);
/* vfs_realpath() for a path of process p, which is relative to cwd: 0 or a negative errno. A sandboxed process is
 * not led through a link in a place that is closed to it. On an error abs is the path the permission check runs
 * on first, or empty. */
long  proc_realpath(struct proc *p, const char *cwd, const char *path, unsigned flags, char *abs);
/* Resolve a path argument of a system call: copy it in, resolve it and ask the sandbox. how: PATH_*. */
long  user_path(struct proc *p, uint64_t upath, char *abs, int access, unsigned how);
/* What stat() of such a path finds, with its number: 0 or a negative errno. follow: a link as the last name */
/* For the stat calls only: a folder above the app's own ones is answered with its type, owner and mode */
long  user_stat_at(struct proc *p, int dirfd, uint64_t upath, bool follow, struct vstat *st, uint64_t *ino);
/* The same for a path of an *at() call: relative to the folder descriptor dirfd (AT_FDCWD: the working one) */
long  user_path_at(struct proc *p, int dirfd, uint64_t upath, char *abs, int access, unsigned how);
long  kernel_path_at(struct proc *p, int dirfd, char *path, char *abs, int access, unsigned how);

/* ---- file locks (proc/filelock.c) ---- */
long  filelock_fcntl(struct proc *p, int fd, const struct pfd *f, int cmd, uint64_t arg);   /* F_GETLK, F_SETLK(W) */
uint32_t filelock_node(const struct pfd *f);                /* the file a descriptor can have record locks on, or 0 */
void  filelock_closed(struct proc *p, uint32_t node);       /* one of p's descriptors of that file is gone */

/* ---- architecture (arch/<arch>/) ---- */
long  user_run(uint64_t entry, uint64_t user_sp, uint64_t *kctx);
/* Run the loaded process p in the calling task, from pc with the stack sp; returns when it ends (proc/proc.c) */
long  proc_user_run(struct proc *p, uint64_t pc, uint64_t sp);
long  proc_user_run_frame(struct proc *p, const uint64_t *frame);  /* the same, from saved registers (vfork) */
void  user_return(uint64_t *kctx, long code) __attribute__((noreturn));
bool  arch_thread_init(struct uthread *u);  /* per-thread memory of the architecture (FP state); false: none left */
void  arch_proc_enter(struct proc *p);      /* just before user_run */
void *arch_proc_leave_frame(struct proc *p);    /* a trap frame that returns from user_run() with p->exit_code */
void  arch_proc_gone(struct proc *p);       /* the process is being destroyed: forget cached state */
/* May a program's value become its thread pointer? Above user space is refused: on x86-64 a non-canonical one
 * faults the kernel where it loads the register. Every value of a program goes through this before arch_set_tls(). */
static inline bool user_tls_ok(uint64_t value) { return value < USER_TOP; }
void  arch_set_tls(struct uthread *u);      /* u is the running thread: load u->tls into the CPU's thread pointer */
/* What a new thread starts with: the general registers and pc of the calling system call ('a' is what a
 * SYSCALL_FRAME() handler got), 0 as the result, sp as the stack (0: the caller's) and the processor state of
 * a fresh start in user mode. false: pc or sp is no user address. */
bool  arch_thread_frame(struct uthread *u, const uint64_t *a, uint64_t sp);
void  arch_user_start(const uint64_t *frame) __attribute__((noreturn));   /* to user mode with those registers */

/* vfork(): u (not running yet) takes over the caller's thread pointer and FP registers */
void  arch_thread_inherit(struct uthread *u);
/* user_run() for a process that starts with all the registers of a frame */
long  user_run_frame(const uint64_t *frame, uint64_t *kctx);

/* ---- threads and futexes (proc/thread.c, proc/futex.c) ---- */
void  proc_thread_release(struct proc *p, struct uthread *u);  /* a thread that is over: give back what it held */
void  proc_thread_exit(struct proc *p, int code) __attribute__((noreturn));
/* The robust mutexes on `list` that thread tid still holds are marked as left by a dead owner */
void  proc_robust_exit(struct proc *p, uint64_t list, uint32_t tid);    /* exit(): this thread only */
/* exit_group(), a kill of itself, a fault: the process ends, with this as its record */
void  proc_group_exit(struct proc *p, int code, int reason, uint64_t addr) __attribute__((noreturn));
void  futex_leave(struct uthread *u);                          /* out of its bucket, if it is in one */
long  futex_wake(struct proc *p, uint64_t uaddr, int count, uint32_t bitset, bool private);
uint64_t arch_user_hwcap(void);             /* AT_HWCAP: the CPU features a program may use (Linux's bits) */

/* ---- shared read-only page and system image ---- */
void  syspage_init(void);
/* The atlases and icon masks of the interface sizes 90, 125 and 150 % (proc/atlas.c, docs/graphics/ui-scale.md) */
uint64_t atlas_art_user(void);                  /* the icon art in programs, 0: no memory for it */
void  atlas_syspage(struct c3_syspage *sp);     /* where programs find them */
bool  atlas_map(struct proc *p);                /* map their range into a new address space */
/* Unpack what drawing at percent needs, once; it stays until the system restarts. Call it before the kernel
 * draws at that size and before the size is told to anybody. false: no memory, keep the size in use. It may
 * sleep. 100 and a size without atlases: true, nothing to do. */
bool  atlas_use(int percent);
void  syspage_tick(void);
void *syspage_addr(void);
/* start and end: where the file was linked into the image. After sysimg_release() the memory there is the page
 * pool's: only the size may be taken from them, the bytes come through sysimg_read() or the page cache. */
struct sysapp { const char *name; const uint8_t *start, *end, *sums; };
const struct sysapp *sysimg_find(const char *name);
const struct sysapp *sysimg_at(int i);
/* ---- the system programs as data (proc/sysimg.c) ---- */
void  sysimg_release(void);         /* once, before the first process: give the image's memory up if it can be read */
bool  sysimg_released(void);
struct pgfile;
int   sysimg_open(const struct sysapp *sa, struct pgfile **out);    /* its pages in the cache, one reference */
int   sysimg_read(const struct sysapp *sa, uint64_t off, void *dst, uint64_t n);    /* 0 or -errno */
bool  sysimg_damaged(void);         /* a page read from the running slot did not match its sum */
/* Do the len bytes in whole pages at buf, those from byte off of a program on, have these SHA-256 page sums? */
bool  sysimg_sums_match(const uint8_t *sums, uint64_t off, const uint8_t *buf, uint32_t len);
/* ---- updated copies of system programs (proc/sysupdate.c, include/sysapp.h) ---- */
/* The pages of the newest usable updated copy of `id`, checked as they are read; false: run the factory copy.
 * *copy says which one it is, for sysupdate_crashed(). */
bool  sysupdate_open(const char *id, struct pgfile **out, uint64_t *size, uint32_t *copy);
void  sysupdate_unloadable(const char *id, uint32_t copy);      /* the loader could not load it */
void  sysupdate_ended(struct proc *p, long code);               /* a program ended with this status: a crash? */
const char *proc_cmd_name(int n);                   /* the names programs are run by: system apps, then aliases */

void  procs_init(void);
void  procs_start(void);                    /* the tasks of the process layer, once init has its pid */
int   proc_gen_procs(char *b, int max);     /* /proc/procs */
