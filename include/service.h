/* Service manager: what the rest of the kernel may call. The manager is the init task (kernel/init.c);
 * the service file format and the "service" command are described in docs/system/services.md. */
#pragma once
#include "kernel.h"

void init_wake(void);                           /* let init look at its services now; safe in an interrupt handler */
bool svc_name_reserved(const char *name);       /* is this the name of a system service? (for installers) */
int  init_proc_services(char *b, int max);      /* /proc/services */
#define SVC_PROC_SIZE 4608                      /* bytes it can need: a header and 32 lines of at most 140 */

/* For the installer (kernel/pkg.c): the background tasks of packages. */
void svc_pkg_stopping(const char *id);          /* before files change: its tasks are ended and stay so */
void svc_pkg_installed(const char *id);         /* after an install or update, or one that failed: read them again */
void svc_pkg_removed(const char *id);           /* the app is gone: forget its tasks and their switches */
int  svc_pkg_room(const char *id);              /* how many tasks of this app fit into the service table */

/* The switch of an app's task, for the system call of proc/sys_svc.c: 0, -1 no task of that name, -3 the choice
 * could not be saved. */
int  svc_switch_task(const char *name, bool on);

/* For a service that init starts on demand. service_listen_fd() gives the listening socket init holds for
 * the calling service (once per start), or -1 if it was started another way and has to open its own. The
 * socket stays init's: never close it. *idle_s: end after this many seconds without a connection (0: never),
 * and call service_idle_exit() first, so that the end does not count as a failure. */
int  service_listen_fd(uint32_t *idle_s);
void service_idle_exit(void);

/* A request to the init task: for code that must change state only init may touch. Between begin and end
 * the caller owns the one request slot (other callers wait), so it may fill fixed staging memory that fn
 * reads; fn runs in the init task and its result is returned. Not for interrupt handlers. */
void init_request_begin(void);
int  init_request_run(int (*fn)(void));
void init_request_end(void);
