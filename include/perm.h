/* perm.h - where the sandbox plugs into the system call path.
 *
 * The process layer calls these hooks; it does not decide anything itself. proc/perm_default.c holds weak
 * versions that allow everything. The sandbox replaces them by defining functions with the same names.
 * System apps (struct proc.is_system) never reach the hooks. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct proc;

/* Permission classes a system call can require (struct sysent.perm). File access is not a class: it is
 * decided per path by perm_check_path(). */
enum {
    PERM_NONE = 0,
    PERM_NETWORK,           /* sockets */
    PERM_CLIPBOARD,         /* read or write the shared clipboard */
    PERM_LAUNCH,            /* start other apps */
    PERM_SETTINGS_WRITE,    /* change system settings */
    PERM_SYSTEM,            /* end other apps, set the clock, manage users, power off */
    PERM_SCREEN,            /* read the screen or other apps' windows */
    PERM_INPUT,             /* see input that is not addressed to the app's own windows */
    PERM_AUDIO,
    PERM_CAMERA,
    PERM_NOTIFY,            /* post notifications */
    PERM_KEYCHAIN_OTHERS,   /* ask the keychain app for another app's secret */
    PERM_NET_LISTEN,        /* accept incoming network connections (a third party: by port, local network) */
    PERM_DEV_INSTALL,       /* install development builds (restricted to the vendor's apps) */
    PERM_WINDOWS,           /* list the open windows (win_list) */
    PERM_WINDOW_THUMBNAILS, /* small pictures of them (win_thumbnail) */
    PERM_GPU,               /* open the GPU device (/dev/gpu0) */
    PERM_COUNT
};

enum { PERM_ACC_READ = 1, PERM_ACC_WRITE = 2 };

/* Who may reach a socket this process listens with (net/firewall.c holds each socket to it, on or off) */
enum { PERM_LISTEN_NONE = 0, PERM_LISTEN_LAN, PERM_LISTEN_ANY };
int  perm_listen_scope(const struct proc *p);
int  perm_check(const struct proc *p, int perm);                                /* 0 = allowed, or -EACCES */
int  perm_refused(const struct proc *p, int perm);        /* never asks: -EACCES if already refused, else 0 */
int  perm_raw_refused(const struct proc *p);   /* never asks: -EACCES unless p may ever hold a raw network socket */
int  perm_check_path(const struct proc *p, const char *abs_path, int access);   /* abs_path is resolved and normalized */
int  perm_check_launch(const struct proc *p, const char *command_line);         /* after perm_check(PERM_LAUNCH): may it start this? */
int  perm_check_setting(const struct proc *p, const char *key, bool write);     /* may it read (or write) this settings key? */
/* May this process have writable memory made executable (run code it generated)? The process layer asks
 * once, when a program starts (spawn and execve), and keeps the answer for the life of the process.
 * false unless the sandbox says yes. */
bool perm_jit_allowed(const struct proc *p);
/* Is abs_path (resolved, normalized) a file of a shared library the process's app depends on? It may be read,
 * also by a helper without the files right, never written. May sleep: the caller holds no lock. */
bool perm_dependency_file(const struct proc *p, const char *abs_path);
/* The codec readers (sbx_codec_folder()): a program of the system image that loads libraries from outside it. It
 * is known by its program, not by is_system, which the loader clears for one that runs such libraries. */
bool perm_codec_reader(const struct proc *p);
/* May p, which has no files right, read abs because it is a codec reader and abs is in its folder? Only if the
 * folder and everything above it is root's and nobody else may write it. The sandbox is not asked. */
bool perm_codec_file(const struct proc *p, const char *abs_path);
/* May p name abs (resolved) as its dynamic linker although abs is outside the system? Only a codec reader started
 * without files, network, windows and spawning, for a loader in its folder, root's as above. May sleep. */
bool perm_loader_allowed(const struct proc *p, const char *abs_path);
/* May a program at this resolved path be started as a helper of the caller's app: one of its own libexec/, or of
 * a library it depends on? It says which programs, not who may ask. May sleep: the caller holds no lock. */
bool perm_helper_allowed(const struct proc *caller, const char *path);
/* For the display server, which checks "windows" again every time it tells a program about a change:
 * perm_windows_ref() names the program's application, and perm_windows_allowed() says whether that
 * application `app` of user `uid` still has the permission. It never asks the user. */
int  perm_windows_ref(const struct proc *p);
bool perm_windows_allowed(int ref, const char *app, int uid);
/* Would perm_check_path() answer 0 without asking the user? It never asks. For a path that is not yet known to
 * be the one that will be used: nothing is told and nobody is asked about it. */
bool perm_path_granted(const struct proc *p, const char *abs_path, int access);
/* Is abs_path (no link, no "." or ".." in it) a folder on the way to a folder the process's app always has? stat()
 * may then tell that it is a folder and who owns it, whatever perm_path_granted() says. Never asks. */
bool perm_path_ancestor(const struct proc *p, const char *abs_path);
/* The same for an application that need not be running: `ref` and `app` from perm_windows_ref(), of user `uid`.
 * Only what the app's own folders and the user's grants open. False for an app that is gone. */
bool perm_app_path_granted(int ref, const char *app, int uid, const char *abs_path, int access);
/* May a file at abs_path never be handed to the sandboxed process p by drag and drop, whoever offers it? */
bool perm_drop_closed(const struct proc *p, const char *abs_path);
/* Is the link at this path (resolved up to it) in a place that is always closed to the process? It is then not
 * followed. Asked under the file system's lock: it takes no lock and asks nobody. */
bool perm_link_closed(const struct proc *p, const char *link);
/* Has this user's Developer switch been turned on? The sandbox keeps the switch; the process layer asks each time
 * a program that could get the developer mark starts, and never keeps the answer (docs/security/developer-mark.md). Called
 * from a task that may sleep and read files. */
bool perm_developer_enabled(uint16_t uid);
void perm_proc_start(struct proc *p);       /* a process was created: app_id, is_system and manifest are set */
void perm_proc_exit(struct proc *p);        /* it is being destroyed: release p->sandbox */
