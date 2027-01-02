/* Who may open /dev/compose and draw the screen (proc/composer.c, docs/graphics/gpu-device.md). The rule alone, without the
 * kernel's types, so that tests/host/compose_gate_test.c can walk through it. */
#pragma once
#include <stdbool.h>
#include <string.h>

/* The account of the GPU composer (kernel/gpudesktop.c). No line of /etc/passwd names it, so nobody signs in as it,
 * accounts start at 1000, and only the process that gets the role below is ever started under it. */
#define COMPOSER_UID 90

/* The package of the OS vendor that holds the composer, and where it is in it. 1.1.0 is the first with it here; a
 * 2.x would speak another protocol with the kernel. */
#define COMPOSER_PKG        "meo-vulkan"
#define COMPOSER_PKG_DIR    "/data/apps/" COMPOSER_PKG
#define COMPOSER_PATH       COMPOSER_PKG_DIR "/libexec/composer"
#define COMPOSER_MIN_VCODE  ((1u << 20) | (1u << 10))       /* 1.1.0 */
#define COMPOSER_END_VCODE  (2u << 20)

struct compose_caller {
    unsigned uid;
    bool role;                  /* proc->composer: started by gpudesktop from the signed package */
    bool is_system;             /* a program of the system image */
    bool confined;              /* an app's code or a helper (proc_confined()) */
    bool restricted;            /* started with rights taken away, or restricted itself */
    bool roots_file;            /* its file and the folders above it: root's, and nobody else may write them */
};

static inline bool compose_may(const struct compose_caller *c)
{
    if (c->role) return c->uid == COMPOSER_UID;
#ifdef COMPOSER_ROOT
    /* A test image only: a system program of root, or a program on the disk, outside every sandbox, that nobody
     * but root could have written */
    return !c->uid && (c->is_system || (!c->confined && !c->restricted && c->roots_file));
#else
    return false;
#endif
}

/* May this process submit to the GPU without root, and before the others? The composer needs it before it opens
 * /dev/compose: Vulkan submits while it makes its device, and `composer selftest` never opens it. holds: it has
 * /dev/compose open; failed: it was given up while it had. */
static inline bool compose_may_submit(const struct compose_caller *c, bool holds, bool failed)
{
    if (holds && failed) return false;
    if (c->role) return c->uid == COMPOSER_UID;
#if defined(COMPOSER_ROOT) || defined(C3_TESTS)
    return holds;               /* a composer without the role: compose_open() let it in */
#else
    return false;
#endif
}

/* What the composer may open, before the owner and mode of the path are looked at (abs: resolved): its package,
 * read only, and its devices. No library, configuration or /etc/ld.so.preload from anywhere else. */
enum { COMPOSE_PATH_NEVER, COMPOSE_PATH_DEVICE, COMPOSE_PATH_PACKAGE };
static inline int compose_path(const char *abs, bool write)
{
    static const char dir[] = COMPOSER_PKG_DIR;
    if (!strcmp(abs, "/dev/gpu0") || !strcmp(abs, "/dev/compose") || !strcmp(abs, "/dev/null")) return COMPOSE_PATH_DEVICE;
    size_t n = sizeof(dir) - 1;
    if (write || strncmp(abs, dir, n) || (abs[n] && abs[n] != '/')) return COMPOSE_PATH_NEVER;
    return COMPOSE_PATH_PACKAGE;
}

/* May this process make another? Asked by every way of doing it: C3_spawn, execve() and vfork() (and fork(), when
 * it comes). The composer makes none, so that nothing but it ever runs under its account. */
static inline bool compose_may_start(bool role) { return !role; }

/* How much memory the composer's process may take: it uses about 90 MB */
#define COMPOSER_MEM_MB     256u

/* Whether a process may be started under the composer's account: only the composer itself */
static inline bool compose_uid_ok(int uid, bool role) { return uid != COMPOSER_UID || role; }
