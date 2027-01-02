#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include "hal.h"

/* C3OS_VERSION and C3OS_SYSVER: the OS build generates them from make's VERSION (docs/system/updates.md) */
#ifdef C3OS_VERSION_HEADER
#include "c3version.h"
#else
#define C3OS_VERSION "0.0.0"            /* a file built on its own, outside the OS build */
#endif

extern const char os_build[];            /* build number, YYYYMMDDHHMM UTC (lib/build_number.c) */

/* ---- lib ---- */
void  *memset(void *d, int c, size_t n);
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
size_t strlcpy(char *d, const char *s, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strcpy(char *d, const char *s);
char  *strstr(const char *h, const char *n);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
bool   parse_u32(const char *s, uint32_t *out);
int    atoi(const char *s);
/* Random numbers from the kernel CSPRNG (lib/random.c). It gives no output before it has been seeded
 * with hardware entropy: random_bytes() waits for that, random_get() returns -1 instead of waiting. */
void   random_bytes(void *out, size_t n);
int    random_get(void *out, size_t n);         /* 0, or -1 if the generator is not seeded yet */
bool   random_seeded(void);
void   random_mix(const void *data, size_t n);  /* extra input; never counted as entropy */
void   random_stats(uint32_t *reseeds, uint64_t *requests);
#define GRND_NONBLOCK 1
int    getrandom(void *buf, size_t n, unsigned flags);  /* n, or -1 (GRND_NONBLOCK and not seeded yet) */

typedef void (*putc_fn)(void *ctx, char c);
void kvfmt(putc_fn put, void *ctx, const char *fmt, va_list ap);
int  ksnprintf(char *buf, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* ---- log ---- */
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kvprintf(const char *fmt, va_list ap);
int  klog_read(char *out, int max);
uint32_t klog_time_ms(void);            /* the time stamp of a log line written now */
/* The log ring in memory, for dmesg and syslogd (kernel/klog.c). Large enough for a whole boot and a long burst
 * of a driver's lines; a power of two. */
#define KLOG_SIZE (256u * 1024)

/* ---- tty: abstraction that lets the shell run on the UART now and SSH later ---- */
struct tty {
    int  (*getc)(struct tty *t);                 /* block until one character arrives; -1 = terminal gone */
    int  (*avail)(struct tty *t);                /* number of characters waiting */
    void (*write)(struct tty *t, const char *s, int n);
    void *priv;
    struct tty *term;                            /* the interactive terminal behind this tty */
    uint8_t pipe;                                /* non-zero: the input is not a terminal. 1 = data from a pipe or
                                                    from "< file" (getc gives -1, read gives 0 at its end),
                                                    2 = no input at all; 0 = a terminal */
    volatile uint8_t *gone;                      /* pipeline stage: non-NULL, and set when nobody reads its output */
    bool (*input_ended)(struct tty *t);          /* pipeline stage: nothing waiting and nothing will come; else NULL */
    int  (*read)(struct tty *t, void *buf, int n);   /* optional: a block of piped input at once (0 = its end);
                                                    NULL = use getc. See shell_stdin_read(). */
    struct tty *err;                             /* where error messages go ("2>"); NULL = the same place as output */
    const void *input_key;      /* NULL, or what poll_notify() is called with when input arrives here without a
                                   poll_notify() for the tty itself (a pipeline stage: its pipe) */
    uint8_t ansi;               /* a terminal that takes ANSI colours: a pty, ssh with a terminal */
    uint16_t cols;              /* its width as it told it (ssh), 0 = not known; a pty: tty_winsize() */
    bool (*hungup)(struct tty *t);  /* optional: the line behind a terminal has dropped; NULL = cannot */
    /* optional: keys that were taken from the terminal and not read (a program that ended before it read what was
       typed after its command line) go back in front of what waits, for the shell. NULL = they are lost. */
    void (*unread)(struct tty *t, const char *s, int n);
};
static inline struct tty *tty_err(struct tty *t) { return t->err ? t->err : t; }
int  tty_getc(struct tty *t);                    /* read one key; -1 when the terminal is gone */
void tprintf(struct tty *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void tputs(struct tty *t, const char *s);
/* The tty of the shell that runs a foreground command on t (kernel/app.c puts a tty of its own in front of
 * every such command), or NULL if t is not such a tty. Lets code find the real terminal behind a command. */
struct tty *app_tty_under(struct tty *t);
/* What a Linux program set on the terminal of a command (proc/proc.c). It lasts as long as the command, so the
 * next one finds the terminal as usual, also after a program that crashed. */
struct app_termios {
    uint8_t linux_termios[36];      /* Linux's struct termios; holds nothing until `set` */
    bool set, nonblock;
};
struct app_termios *app_termios(struct tty *t);    /* NULL if t is not the tty of a command */

/* ---- heap ---- */
#define OWNER_KERNEL (-1)
void  heap_init(void);
void *kmalloc(size_t n);
void *kmalloc_owner(size_t n, int owner);
int   heap_caller(void);                    /* the owner of what the calling task allocates with kmalloc() */
void  kfree(void *p);
void *kcalloc(size_t n, size_t size);         /* like kmalloc: owned by the calling task or its app */
void *krealloc(void *p, size_t size);
void  heap_set_owner(void *p, int owner);
void  heap_free_owner(int owner);
void *malloc(size_t n);       /* C names for third-party code: kernel-owned memory */
void *calloc(size_t n, size_t size);
void *realloc(void *p, size_t size);
void  free(void *p);
void  heap_stats(size_t *total, size_t *used, size_t *largest_free, uint32_t *blocks);
/* Something the display server looks at has changed: it sleeps until told (gui/compositor.c). Any context. */
void  gui_wake(void) __attribute__((weak));
uint32_t mem_total_kb(void);     /* all the RAM the system manages (fs/proc.c): /proc/meminfo's MemTotal */
uint32_t mem_used_kb(void);      /* programs and kernel, without the file cache (fs/proc.c): /proc/meminfo's MemUsed */
/* kmalloc_owner() from memory a 32-bit device can reach, or NULL */
void *kmalloc_low(size_t n, int owner);

/* ---- task / scheduler ---- */
#define MAX_TASKS   128         /* kernel tasks and processes: the first slots of tasks[]. At most 128: ARM64 ASIDs */
#define MAX_SLOTS   1024        /* the threads of processes take the slots from MAX_TASKS on */
#define PRIO_MAX    3           /* task priorities are 1 to this; 0 is the idle tasks' */
#define TICK_HZ     1000
#define TIME_SLICE  10      /* ms */
#define STACK_FILL  0xA5    /* unused stack bytes hold this pattern: task_stack_used(), the overflow check */

/* T_ENDED: a child that waits for its parent's wait4(): everything is released, only the slot, its serial and
 * the exit record are left. */
enum { T_FREE = 0, T_NEW, T_READY, T_RUNNING, T_SLEEPING, T_BLOCKED, T_ZOMBIE, T_ENDED };

/* How a task ended. Kept in its slot from the moment it ends; handed to task_wait() and the exit hooks when
 * the dead task is collected (task_reap). */
enum { EXIT_NORMAL = 0,     /* it returned or called exit: code is its exit code */
       EXIT_FAULT,          /* it faulted: code 128 + 11; for a user process addr is the address it touched */
       EXIT_KILLED,         /* ended by task_kill(), or together with the task it belonged to: code 128 + 9 */
       EXIT_LIMIT,          /* a user process ran into a memory limit (its own mem_max or the pool) */
       EXIT_NOSTART };      /* proc_spawn(): the program could not be started; code is the errno (2 = ENOENT ...) */
typedef struct { volatile int count; } sem_t;
struct task_exit { int16_t code; uint8_t reason; uint64_t addr; };

/* A link of a list the scheduler keeps (kernel/sched.c): NULL, NULL when in none */
struct dlink { struct dlink *next, *prev; };

struct task {
    void     *sp;           /* MUST be at offset 0: trap_entry reads/writes this field */
    struct cpu *cpu;        /* MUST be next: the core it runs on, or last ran on (NULL: never ran) */
    int       id;
    char      name[16];
    uint8_t   state;
    uint8_t   prio;         /* 0 = idle, higher number = higher priority */
    uint8_t   raised;       /* depth of task_prio_raise() */
    uint8_t   own_prio;     /* while raised: the priority to go back to */
    uint8_t   lent;         /* the scheduling level a waiter for an rmutex it holds lends it (0: none) */
    uint8_t   rmutexes;     /* rmutexes it holds; the loan ends when the last one is given back */
    uint32_t  slice_end;    /* the tick at which its time slice is over */
    uint64_t  wake_us;      /* platform_time_us() at which a sleep or a timed wait ends (0: none) */
    uint64_t  ready_us;     /* platform_time_us() when it was last made ready: /proc/schedlat */
    void     *wait_obj;
    bool      timed_out;
    bool      granted;      /* woken by sem_pass(): what it waited for is its own */
    struct dlink ready_link;    /* in the ready list of its rank while T_READY */
    struct dlink sem_link;      /* among the waiters of semaphores while blocked on one */
    struct dlink timer_link;    /* among the tasks with a wake_us */
    uint8_t  *stack;
    uint32_t  stack_size;
    uint64_t  runtime;      /* microseconds spent running */
    uint32_t  wakeups;      /* times it became ready after a wait */
    uint32_t  idle_wakes;   /* times an idle core took it: it was what ended the core's idling */
    struct tty *tty;
    char      cwd[1024];    /* current working directory: VPATH_MAX (vfs.h), which this header cannot see */
    uint16_t  uid, gid;     /* credentials, inherited from the creating task */
    uint16_t  dev_uid;      /* of a shell's task: the user whose developer mark it holds, 0: none. Never inherited:
                               who may pass it on copies it (proc/devmark.c) */
    uint32_t  serial;       /* unique per task_create: tells a reused slot from the old task */
    uint8_t   flags;        /* TF_* */
    uint32_t  last_run;     /* when it last got the CPU (a counter of scheduling decisions) */
    uint8_t   woke;         /* just became ready after waiting: runs before equals that never wait */
    uint8_t   spent;        /* used a whole time slice since it last waited: no focus level (kernel/sched.c) */
    uint8_t   parent;       /* task this one dies with (0 = none): threads die with their app, a
                               foreground app dies with the shell that waits for it */
    uint8_t   app;          /* for a thread: the task that owns its memory (0 = the task itself) */
    uint8_t   nokill;       /* depth of task_nokill_enter(): while non-zero a kill is postponed */
    uint8_t   boot_core;    /* only the boot core runs it (task_to_boot_core) */
    void     *proc;         /* user process running in this task (struct proc, proc.h), or NULL */
    void     *thread;       /* with proc: what this thread of it has of its own (struct uthread, proc.h) */
    uint16_t  threads;      /* of a process's first task: its other threads not yet collected */
    uint64_t  threads_runtime;  /* and the microseconds of those that are */
    struct task_exit exit;  /* how it ended (valid once it is a zombie); written by task_exit_note() only */
    bool      exit_set;
    /* children that wait4() can collect (task_child_*) */
    bool      waitable;     /* started by C3_spawn and not yet waited for: its parent may wait4() for it */
    uint32_t  parent_serial;/* with parent: names that exact task */
    uint8_t   pgrp;         /* of a process's first task: its process group, 0: one of its own (proc/pgrp.c) */
    uint32_t  maker;        /* of a process an installed app or a developer program made: whom it counts
                               against (proc/spawn.c), 0: none. Stays until the slot is free */
    sem_t     child_ended;  /* this task sleeps on it in wait4, or a first thread until its threads are gone */
    char    **envp;         /* the exported variables of the shell that runs a program in this task, or NULL */
};

#define TF_BG     1      /* runs in the background: no terminal input */
#define TF_KILLED 2      /* killed inside a no-kill section: ends when it leaves the section */
#define TF_ESSENTIAL 4   /* the system cannot run without it: task_kill() refuses (list in kernel/sched.c) */

#define TF_WAIT4  64     /* inside task_child_wait(): wake it when a child of its process ends */
#define TF_SIGNAL 32     /* a user thread with a signal to deliver, or a mask to put back, on its way out of
                            the kernel (proc/signal.c): the one test on that way */
#define TF_THREAD 8      /* a further thread of the process of task 'app'; parent is that task too */
#define TF_EXIT   16     /* its process ends (another thread called exit_group): leave user_run() as soon as
                            no kernel lock is held */

#include "smp.h"            /* struct cpu, this_cpu(), current_task, need_resched, irq_nesting */

extern struct task  tasks[MAX_TASKS];   /* tasks[0] is the idle task of core 0; other cores have their own, also with id 0 */
/* A task by its id, also a thread's: below MAX_TASKS it is &tasks[id]; a thread slot exists once a thread has
 * used it (NULL before) and then stays where it is, so a pointer to it never dangles */
struct task *task_at(int id);
extern int task_top;                    /* one past the highest slot that exists: what the scheduler looks at */

/* Is t `from` itself, or a child of it, or of a child of it, and so on, while all of those live? */
bool task_descends(const struct task *t, const struct task *from);

/* The task that owns this task's memory, files and children: itself, or the first task of its process (of
 * its app, for a kernel thread) */
#define task_home(t) ((t)->app ? &tasks[(t)->app] : (t))

/* Threads of a user process (kernel/sched.c; used by proc/). A thread is a task with TF_THREAD on a stack the
 * caller gives; task_thread_create() does not run it yet, task_thread_start() does. The caller is in a no-kill
 * section from the one to the other. The process layer frees the stack in task_thread_reap(). */
int  task_thread_create(void *stack, uint32_t stack_size, void (*fn)(void *), void *arg, void *thread);
void task_thread_start(int id);
void task_threads_end(void);            /* end every other thread of the calling task's process */
void task_process_exit(void);           /* from a further thread: make the first task leave user_run() */
uint64_t task_runtime_all(const struct task *t);  /* run time of a task and of its process's further threads */
void task_thread_reap(struct task *t);  /* provided by proc/: give back what a dead thread had */
void task_proc_leave(void);             /* provided by proc/: leave user_run() for a process that is exiting */
void *task_proc_leave_frame(struct task *t);    /* provided by proc/: a new trap frame that calls it */
/* Milliseconds (TICK_HZ) since the scheduler started. Read from the hardware counter each time: right on every
 * core, also after a long sleep of the boot core. It wraps after 49 days: compare differences. */
uint32_t sched_ticks(void);
#define ticks sched_ticks()
void sched_idle(void);                  /* one wait of a core's idle task */

void sched_init(void);
void sched_tick(void);
void sched_pick(void);
int  task_create(const char *name, void (*fn)(void *), void *arg, uint32_t stack_size, int prio, struct tty *tty);
void task_yield(void);
void task_sleep(uint32_t ms);
void task_sleep_until(uint64_t until_us);  /* until platform_time_us() reaches it, to the microsecond */
void task_exit(void) __attribute__((noreturn));
/* End another task and its children. When it returns no core runs them any more, unless the task was inside
 * a no-kill section (below; it ends when it leaves) or the caller has interrupts masked (it cannot wait:
 * the tasks stop right after it unmasks). This is the one place that decides whether a task may be ended, whoever asks (the kill
 * command, Task Manager, a service command, an app): 0, or
 *   KILL_NO_TASK    there is no such task
 *   KILL_PROTECTED  an essential system task (init, the display server, ...): nobody may end it
 *   KILL_DENIED     the task belongs to another user and the caller is not root */
#define KILL_NO_TASK   (-1)
#define KILL_PROTECTED (-2)
#define KILL_DENIED    (-3)
int  task_kill(int id);
/* The same for exactly the task that had this serial: KILL_NO_TASK if its slot holds another task by now.
 * For a caller that kept (id, serial) of a task it started (proc_spawn) and must not hit a later one. */
int  task_kill_serial(int id, uint32_t serial);
/* Children of a process (C3_spawn, wait4). All of them are safe against the child ending at the same time. */
void task_child_adopt(int id);              /* the new task becomes a waitable child of the caller; call with
                                               interrupts masked, before it can run */
int  task_slots_free(uint32_t maker, unsigned uid, int *made);  /* process slots a new one can have, and into *made those
                                               taken for maker and uid; interrupts masked */
int  task_child_count(void);                /* children of the caller, running or ended but not waited for */
bool task_child_serial(int id, uint32_t *serial);   /* is id a child of the caller? */
/* Wait for a child (id, or -1 for any) to end and take its record: the pid; 0 when nohang and none has ended;
 * -1 when there is no such child. */
int  task_child_wait(int id, bool nohang, struct task_exit *out);      /* -1: no such child; -2: a signal */
void task_children_drop(struct task *t);    /* the process in task t ends: its children end, records go */
/* Record how task t ends (EXIT_*). Only the first record counts. */
void task_exit_note(struct task *t, int code, int reason, uint64_t addr);
/* For a task that ran a process and continues (proc_exec): the next record may replace that of the process. */
void task_exit_reopen(struct task *t);
const char *task_kill_strerror(int err);
bool task_essential(int id);                  /* is that task protected from task_kill()? */
void task_mark_essential(int id);             /* by the creator of a system task; its name must be on the list */
int  task_set_essential(int id, bool on);     /* root only (it checks the uid, nothing else): protect or unprotect any
                                                 task; 0 or KILL_*. A system call that reaches it must be registered
                                                 with PERM_SYSTEM, since the sandbox is enforced at that gate */
void task_reap(void);          /* collect dead tasks now (the reaper task does it; use task_make_room()) */
void task_make_room(void);     /* call before masking interrupts around task_create(): waits up to 1 s for a free
                                  slot while dead tasks are being collected */
void reaper_init(void);        /* kmain: start the task that collects dead tasks */
/* Sections that must run to their end: the task holds a kernel lock or a filesystem operation is half done.
 * A task killed inside one keeps running until it leaves it (rmutex, the VFS lock and the network core lock
 * do this themselves). */
void task_nokill_enter(void);
void task_nokill_leave(void);
/* For a lock that low priority tasks share with others (kernel/sched.c): the calling task runs at normal priority
 * at least, until as many task_prio_restore(). task_prio_lower() is how somebody else lowers a task meanwhile. */
void task_prio_raise(void);
void task_prio_restore(void);
void task_prio_lower(struct task *t, int prio);
/* The display server names the task whose window has the keyboard (-1: none): the threads of its process go
 * before the others of normal priority (kernel/sched.c, docs/kernel/scheduler.md "Picking a task"). */
void sched_focus(int task);
/* Priority inheritance of the rmutex (kernel/ksync.c): `to` holds a lock the calling task is about to wait for, so
 * it runs at the caller's level at least until it holds no rmutex. Interrupts masked by the caller. */
void task_lend(struct task *to);
/* True when a kill of the calling task arrived inside such a section and waits for task_nokill_leave(). No
 * lock, never sleeps. The contract for a call that can block inside a section (a socket call, a wait that
 * holds a lock): wait in slices (a timeout of a few hundred ms, never for ever); after each slice, if
 * task_kill_pending(), undo whatever is half started, return -EINTR and reach task_nokill_leave(), where the
 * task ends. For a process that is the end of the whole process: the system call never returns to it.
 * A wait outside any section needs none of this: the kill ends the task at once. */
bool task_kill_pending(void);
/* Is that exact task (not a later one in its slot) still running? A task that has been ended counts as
 * alive until no core runs it any more: only then is it safe to free what it was using. */
bool task_alive(int id, uint32_t serial);
bool task_on_cpu(const struct task *t);       /* is a core running it right now? */
/* Wait until that exact task has ended and been collected, and learn how (out may be NULL). timeout_ms 0 waits
 * for ever. 0 = *out is filled in; -1 = still running after the timeout; -2 = no such task any more (it ended
 * before the call and its slot was reused, or the wait table is full: TASK_WAITERS at once). */
int  task_wait(int id, uint32_t serial, struct task_exit *out, uint32_t timeout_ms);
/* Call fn for every task that ends, when it is collected. The order in task_reap() is fixed: the process,
 * files, stack and heap blocks of the task are released; then the hooks run, with interrupts on, while the
 * slot is still taken (T_ZOMBIE); then, in one step with interrupts masked, the waiters of task_wait() get
 * the record and the slot becomes free. fn runs in the collecting task (mostly the reaper), so it must not
 * sleep or take a lock that a sleeping task may hold: post a semaphore or set a flag. Up to TASK_EXIT_HOOKS
 * registrations, never removed. 0, or -1 when the table is full. */
int  task_exit_hook(void (*fn)(int id, uint32_t serial, const struct task_exit *how));
void task_fault(void);         /* called by the arch trap code when the current task faults */
uint32_t task_stack_used(const struct task *t);

void sem_init(sem_t *s, int count);
void sem_wait(sem_t *s);
bool sem_wait_timeout(sem_t *s, uint32_t ms);
bool sem_wait_until(sem_t *s, uint64_t until_us);   /* false once platform_time_us() reached until_us (0: no limit) */
void sem_post(sem_t *s);    /* safe to call from an ISR */
/* sem_post() for a lock: what is given back goes to the task that is woken, which nobody can get ahead of, not the
 * caller either. Returns the woken task, NULL if nobody waited. Waiters take turns by
 * priority, then by how long ago they last ran. A caller that wants it again while others wait queues behind them,
 * so this costs a task switch per hand-over: for locks that are held long. A waiter of low priority may get no core
 * for a long time and would keep the lock all that time: wait and hold between task_prio_raise() and
 * task_prio_restore().
 * Only for a semaphore whose every waiter is between task_nokill_enter() and task_nokill_leave(): a task killed
 * after it was handed the unit and before it ran would take the unit with it, and the lock would stay taken. */
struct task *sem_pass(sem_t *s);

/* Switch off or restart on purpose: settings, the log and open files are written first, then the filesystem is
 * closed for good, then the machine goes down. Does not return. Use this, never platform_reboot() directly,
 * for anything a user or a script asks for (kernel/power.c). */
void system_shutdown(bool restart) __attribute__((noreturn));
/* The same asked for by the person at the screen from inside an app (System Settings): the open apps are asked,
 * and the person, if one stays open (docs/ui/lifecycle.md). Returns at once then; the request may be cancelled.
 * Without a desktop to ask on it is system_shutdown(). */
void system_shutdown_request(bool restart);
/* system_shutdown(), but returns when a shutdown is under way already instead of sleeping with it: for the
 * display server, which that shutdown needs in order to ask the apps. */
void system_shutdown_unless_started(bool restart);
/* The same up to the last step, then jump() instead of the reset: for a platform that starts another kernel.
 * jump() does not return. */
void system_handover(void (*jump)(void)) __attribute__((noreturn));
/* True from the first step of system_shutdown() on, never false again. Safe to ask from any task or processor.
 * For code that must not start something long once the system is going down (the updater: no new install,
 * and a running one stops at its next chunk while the disk still takes writes). */
bool system_shutting_down(void);

void init_task(void *arg);
/* What init itself knows, for code that must not be fooled by a task's name (the health check of a
 * system update): is the supervisor running and passing through its loop, and did init start
 * exactly this task (id and serial) as one of its services, and is it still running? */
bool init_supervising(void);
bool init_started(int id, uint32_t serial);
/* The task in which the built-in getty serves the system console, if it is running. The getty code
 * itself records it; no name is involved. */
bool console_service_task(int *id, uint32_t *serial);
void shell_run(struct tty *t, bool banner);
/* A login shell that starts in dir (after /etc/profile) when the current user can enter it. */
void shell_run_in(struct tty *t, const char *dir);
int  shell_exec(struct tty *t, char *line);                 /* run one command line (modified in place) */
int  shell_spawn(const char *line, struct tty *t, const char *name);   /* run it as a new task; returns the PID */
int  shell_spawn_serial(const char *line, struct tty *t, const char *name, uint32_t *serial);  /* ... and its serial */
