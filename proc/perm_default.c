/* Default permission hooks: every check allows, except that nothing may run generated code. The sandbox
 * replaces these (see include/perm.h). */
#include "proc.h"
#include "helper.h"
#include "pathbuf.h"

__attribute__((weak)) int  perm_listen_scope(const struct proc *p) { return PERM_LISTEN_NONE; }
__attribute__((weak)) int  perm_check(const struct proc *p, int perm) { return 0; }
__attribute__((weak)) int  perm_refused(const struct proc *p, int perm) { return 0; }
__attribute__((weak)) int  perm_raw_refused(const struct proc *p) { return 0; }
__attribute__((weak)) int  perm_check_path(const struct proc *p, const char *abs_path, int access) { return 0; }
__attribute__((weak)) int  perm_check_launch(const struct proc *p, const char *command_line) { return 0; }
__attribute__((weak)) int  perm_check_setting(const struct proc *p, const char *key, bool write) { return 0; }
__attribute__((weak)) bool perm_jit_allowed(const struct proc *p) { return false; }
__attribute__((weak)) bool perm_dependency_file(const struct proc *p, const char *abs_path) { return false; }
__attribute__((weak)) bool perm_loader_allowed(const struct proc *p, const char *abs_path) { return false; }
__attribute__((weak)) bool perm_codec_reader(const struct proc *p) { return false; }
__attribute__((weak)) bool perm_codec_file(const struct proc *p, const char *abs_path) { return false; }
__attribute__((weak)) bool perm_path_granted(const struct proc *p, const char *abs_path, int access) { return true; }
__attribute__((weak)) bool perm_path_ancestor(const struct proc *p, const char *abs_path) { return false; }
__attribute__((weak)) bool perm_app_path_granted(int ref, const char *app, int uid, const char *abs_path, int access) { return true; }
__attribute__((weak)) bool perm_drop_closed(const struct proc *p, const char *abs_path) { return false; }
__attribute__((weak)) bool perm_link_closed(const struct proc *p, const char *link) { return false; }
__attribute__((weak)) bool perm_helper_allowed(const struct proc *caller, const char *path)
{
    PATH_BUF(own);                              /* without the sandbox: the app's own libexec/ only */
    const char *name = strrchr(path, '/');
    return own && name && helper_path(caller->app_id, name + 1, own, VPATH_MAX) && !strcmp(own, path);
}
__attribute__((weak)) int perm_windows_ref(const struct proc *p) { return -1; }
__attribute__((weak)) bool perm_windows_allowed(int ref, const char *app, int uid) { return false; }
__attribute__((weak)) bool perm_developer_enabled(uint16_t uid) { return false; }     /* off until the sandbox says */
__attribute__((weak)) void perm_proc_start(struct proc *p) { }
__attribute__((weak)) void perm_proc_exit(struct proc *p) { }
