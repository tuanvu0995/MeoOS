/* System calls of KeyApp, the encrypted vault (0x10B0-0x10BF, include/keyapp.h; the work is done in
 * lib/keyapp_sys.c). Only the KeyApp program of the system image may make them: the check is on the identity
 * the loader gave the process, not on anything the caller sends. The account is the one the process runs as;
 * no call takes a uid. */
#include "proc.h"
#include "c3os_syscall.h"
#include "keyapp.h"
#include "monocypher.h"     /* crypto_wipe(): zeroing that the compiler may not drop */

static bool is_keyapp(const struct proc *p) { return p->is_system && !strcmp(p->app_id, KEYAPP_ID); }

static long sys_keyapp_account(struct proc *p, const uint64_t *a)
{
    char name[KEYAPP_NAME_MAX];
    if (!is_keyapp(p)) return -C3_EACCES;
    if (a[1] < sizeof(name)) return -C3_ERANGE;
    int r = keyapp_account(name, sizeof(name));
    if (r < 0) return r;
    return copy_to_user(p, a[0], name, strlen(name) + 1) ? -C3_EFAULT : r;
}
SYSCALL(C3_keyapp_account, PERM_NONE, sys_keyapp_account);

static long sys_keyapp_verify(struct proc *p, const uint64_t *a)
{
    char password[KEYAPP_PW_MAX + 1];
    if (!is_keyapp(p)) return -C3_EACCES;
    task_nokill_enter();                        /* a kill waits too: it would leave the copy on the dead task's stack */
    long r = strncpy_from_user(p, password, a[0], sizeof(password));
    int wait = 0;
    if (r >= 0) r = keyapp_verify_password(password, &wait);
    crypto_wipe(password, sizeof(password));    /* the only way out from here, a bad pointer included */
    task_nokill_leave();
    if (r >= 0 && a[1] && copy_to_user(p, a[1], &wait, sizeof(wait))) return -C3_EFAULT;
    return r;
}
SYSCALL(C3_keyapp_verify, PERM_NONE, sys_keyapp_verify);

static long sys_keyapp_vault_dir(struct proc *p, const uint64_t *a)
{
    char dir[KEYAPP_DIR_MAX];
    if (!is_keyapp(p)) return -C3_EACCES;
    if (a[1] < sizeof(dir)) return -C3_ERANGE;
    if (a[2] > 1) return -C3_EINVAL;
    dir[0] = 0;
    int r = keyapp_vault_dir(dir, sizeof(dir), (int)a[2]);
    return copy_to_user(p, a[0], dir, strlen(dir) + 1) ? -C3_EFAULT : r;       /* the path is in the messages of a refusal too */
}
SYSCALL(C3_keyapp_vault_dir, PERM_NONE, sys_keyapp_vault_dir);
