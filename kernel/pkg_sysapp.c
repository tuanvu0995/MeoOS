/* System app updates (docs/packages/packages.md, "System app updates"): who asks, what an administrator approves, and the
 * versions the loader's side reports (include/sysapp.h). The installation itself is in kernel/pkg.c, with the rest of the
 * installer. */
#include "kernel.h"
#include "vfs.h"
#include "session.h"
#include "pty.h"
#include "pkg.h"
#include "pkg_internal.h"
#include "sysapp.h"

static int read_at(void *ctx, uint32_t off, void *buf, uint32_t n)
{
    int fd = *(int *)ctx;
    return vfs_seek(fd, off, 0) == off && vfs_read(fd, buf, n) == (int)n ? 0 : -1;
}

bool pkg_file_system_target(const char *path, char target[PKG_TARGET_LEN])
{
    int fd = vfs_open(path, VO_READ);          /* with the caller's own rights */
    if (fd < 0) return false;
    bool found = pkg_system_target(read_at, &fd, target);
    vfs_close(fd);
    return found;
}

bool pkg_file_local_target(const char *path, char target[PKG_FILE_TARGET_LEN], uint8_t digest[32])
{
    struct pkg_plan plan;
    if (pkg_plan(path, &plan) != PKG_OK) return false;         /* it would be refused: nothing to ask about */
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return false;
    bool found = pkg_file_target(read_at, &fd, plan.lib.id, target, digest);
    vfs_close(fd);
    return found;
}

bool pkg_local_remove_target(const char *id, unsigned flags, char target[PKG_FILE_TARGET_LEN])
{
    struct pkg_info info;
    if (pkg_info(id, &info) != PKG_OK) return false;
    pkg_remove_target(&info, flags, target);
    return true;
}

/* A program's terminal counts: a program can start a command there (pty_spawn), and nothing tells that apart from
 * a person typing. */
bool pkg_asked_by_program(void)
{
    int cols, rows;
    return current_task->proc || tty_winsize(current_task->tty, &cols, &rows);
}

void pkg_take_consent(const char *path, struct pkg_consent *c)
{
    memset(c, 0, sizeof(*c));
    c->program = pkg_asked_by_program();
    if (!c->program) return;
    if (pkg_file_system_target(path, c->target)) {
        c->given = session_admin_use(SESSION_ADMIN_UPDATE_INSTALL, c->target) == 1;
    } else if (current_task->uid) {             /* root needs no approval for a package file */
        struct pkg_plan plan;
        char target[PKG_FILE_TARGET_LEN];
        if (pkg_plan(path, &plan) != PKG_OK || !pkg_file_local_target(path, target, c->digest)) return;
        strlcpy(c->library, plan.lib.id, sizeof(c->library));
        c->file = true;
        c->given = session_admin_use("pkg-install", target) == 1;
    }
}

int pkg_sysapp_versions(const char *id, uint32_t *factory, uint32_t *running)
{
    struct sysapp_state st;
    int r = sysapp_query(id, &st);
    if (r) return r;
    *factory = st.factory;
    *running = st.running;
    return PKG_OK;
}
