/* c3os.h - everything an app needs. See docs/apps/apps.md and the examples in apps/.
 *
 *     #include "c3os.h"
 *
 *     APP(hello, "[name]", "print a greeting")
 *     {
 *         printf("Hello, %s!\n", argc > 1 ? argv[1] : "world");
 *         return 0;
 *     }
 *
 * Drop the file into apps/ and run make. The app is then a shell command.
 * Every app runs as a task of its own: it cannot block the shell, the network or other apps,
 * Ctrl-C ends it, and its memory, files and threads are released when it ends. */
#pragma once
#include "kernel.h"
#include "ksync.h"
#include "vfs.h"
#include "shell.h"

/* ---- defining apps ----
 * APP(name, usage, help) { ...body with argc and argv...; return 0; }
 * Return USAGE to make the shell print the usage line. */
#define USAGE (-2)

/* The entries of a linker-section table must sit back to back: the explicit alignment stops the compiler
 * from padding large objects to 16 or 32 bytes (x86-64 does). */
#define APP_DEFINE(name, usage, help, flags, stack) \
    static int app_##name##_main(int argc, char **argv); \
    static const struct cmd app_##name##_cmd __attribute__((used, section(".apps"), aligned(__alignof__(struct cmd)))) = \
        { #name, usage, help, 0, flags, stack, app_##name##_main }; \
    static int app_##name##_main(int argc, char **argv)

#define APP(name, usage, help)              APP_DEFINE(name, usage, help, 0, 0)
#define APP_STACK(name, usage, help, bytes) APP_DEFINE(name, usage, help, 0, bytes)   /* default: 8192 */
/* A service is an app that init starts at boot and restarts if it ends. See the "service" command. */
#define SERVICE(name, help)                 APP_DEFINE(name, "", help, CMD_ROOT | CMD_SERVICE, 0)

/* ---- terminal ---- */
int  printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int  puts(const char *s);               /* adds a newline */
int  putchar(int c);
int  getchar(void);                     /* waits for a key; -1 if there is no terminal (background) */
bool key_pressed(void);                 /* is a key waiting? */
bool app_input_ended(void);             /* nothing waiting and nothing will come (end of a pipe, no terminal) */
int  readline(const char *prompt, char *buf, int max);     /* length, or -1 on Ctrl-D / no terminal */
void app_raw(bool on);                  /* on: Ctrl-C arrives as key 3 instead of ending the app */

/* ---- running in the background ----
 * "app &" starts any app in the background. An app can also do it itself: */
void app_background(void);              /* give the terminal back to the shell and keep running;
                                           later output goes to the system console */
bool app_in_background(void);

/* ---- time ---- */
uint32_t millis(void);                  /* milliseconds since boot (wraps after 49 days) */
static inline void sleep_ms(uint32_t ms) { task_sleep(ms); }
/* Real time (clock.h): time_now() is UTC seconds since 1970, or 0 while the clock has not been set;
 * time_local() + time_to_date() give calendar fields, time_format() gives "Fri Dec 18 10:53:02 +07 2026". */
#include "clock.h"

/* ---- threads ----
 * Threads are preemptive and end together with their app. The scheduler switches every
 * millisecond, so a busy loop in one thread never stops the others. */
int  thread_start(void (*fn)(void *arg), void *arg);                            /* thread id, or -1 */
int  thread_start_ex(const char *name, void (*fn)(void *arg), void *arg, uint32_t stack_bytes, int prio);
bool thread_running(int id);
typedef struct rmutex mutex_t;          /* recursive lock */
static inline void mutex_init(mutex_t *m)   { rmutex_init(m); }
static inline void mutex_lock(mutex_t *m)   { rmutex_lock(m); }
static inline void mutex_unlock(mutex_t *m) { rmutex_unlock(m); }
/* Semaphores: sem_t, sem_init(&s, count), sem_wait(&s), sem_wait_timeout(&s, ms), sem_post(&s) */

/* ---- memory: released automatically when the app ends ---- */
#define malloc(n)      kmalloc(n)
#define calloc(n, sz)  kcalloc(n, sz)
#define realloc(p, n)  krealloc(p, n)
#define free(p)        kfree(p)

/* ---- files: vfs_open / vfs_read / vfs_write / vfs_close / vfs_stat / ... from vfs.h, plus: ---- */
int  file_read(const char *path, void *buf, int max);       /* whole file; bytes read or a negative VE_* */
int  file_write(const char *path, const void *data, int len);   /* create or replace */
int  file_append(const char *path, const void *data, int len);

/* ---- network ----
 * BSD sockets come from lwIP: #include "lwip/sockets.h" (lwip_socket, lwip_connect, lwip_send, ...)
 * and net_resolve() from net.h. For web pages and APIs, add a route to the built-in web server: */
struct http_req {
    const char *method;                 /* "GET", "POST", ... */
    const char *path;                   /* "/api/led" */
    const char *query;                  /* text after '?', "" if none */
    const char *body;                   /* POST data, "" if none (at most 1 KB) */
    int sock;
    bool started;
};
/* HTTP_ROUTE("/api/hello") { http_printf(req, "hi\n"); }       exact path
 * A path that ends in a star, such as "/files/" followed by "*", matches every path with that start.
 * Handlers run in the web server's task, one request at a time: keep them short. */
struct http_route { const char *path; void (*fn)(struct http_req *req); };
#define HTTP_JOIN2(a, b) a##b
#define HTTP_JOIN(a, b)  HTTP_JOIN2(a, b)
#define HTTP_ROUTE(path) \
    static void HTTP_JOIN(http_route_fn_, __LINE__)(struct http_req *req); \
    static const struct http_route HTTP_JOIN(http_route_, __LINE__) __attribute__((used, section(".http_routes"), aligned(__alignof__(struct http_route)))) = \
        { path, HTTP_JOIN(http_route_fn_, __LINE__) }; \
    static void HTTP_JOIN(http_route_fn_, __LINE__)(struct http_req *req)
void http_begin(struct http_req *req, const char *status, const char *content_type);  /* optional; default "200 OK", text/plain */
void http_printf(struct http_req *req, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void http_write(struct http_req *req, const void *data, int len);
bool http_arg(struct http_req *req, const char *name, char *out, int max);     /* ?name=value or form field, URL-decoded */
