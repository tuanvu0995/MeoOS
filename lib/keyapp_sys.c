/* keyapp_sys.c - the kernel's part of KeyApp (rust/c3apps/src/apps/keyapp.rs): which account it runs for, the
 * check of the login password, and the vault folder. KeyApp reaches these through proc/sys_keyapp.c, and where
 * apps are still linked into the kernel, directly. No cryptography and no vault content is handled here.
 * See docs/security/keyapp-design.md, section 6. */
#include "kernel.h"
#include "keyapp.h"
#include "ksync.h"
#include "session.h"
#include "users.h"
#include "vfs.h"
#include "pathbuf.h"

#define KEYAPP_ROOT "/data/keyapp"

_Static_assert(KEYAPP_NAME_MAX == USER_NAME_MAX, "include/keyapp.h must follow include/users.h");

int keyapp_account(char *name, size_t max)
{
    struct user u;
    int r = user_by_uid(current_task->uid, &u);
    if (r) return r;
    strlcpy(name, u.name, max);
    return user_password_state(u.name) == PW_EMPTY ? KEYAPP_PW_NONE : KEYAPP_PW_OK;
}

/* Which KeyApp tasks have shown the login password, and at which lock count. A lock of the screen raises the
 * count, so the entry stops being good until the password is verified again. A task serial is never reused, so
 * an entry cannot pass to another task. When more tasks than slots are in use the oldest entry goes, and its
 * KeyApp has to ask for the password again. */
#define VERIFIED_SLOTS 8
static struct { uint32_t serial, locks; } verified[VERIFIED_SLOTS];
static unsigned verified_next;

static void verified_note(uint32_t locks)
{
    irq_state_t f = arch_irq_save();
    unsigned slot = verified_next;
    for (unsigned i = 0; i < VERIFIED_SLOTS; i++)
        if (verified[i].serial == current_task->serial) slot = i;
    if (slot == verified_next) verified_next = (verified_next + 1) % VERIFIED_SLOTS;
    verified[slot].serial = current_task->serial;
    verified[slot].locks = locks;
    arch_irq_restore(f);
}

/* May the calling task still change the vault folder? Never while the screen is locked or nobody is signed in,
 * and otherwise only if it has verified the password since the last lock. An account without a password has
 * nothing to verify. */
static bool may_write(const char *name)
{
    if (session_state() != SESSION_ACTIVE) return false;
    if (user_password_state(name) == PW_EMPTY) return true;
    uint32_t locks = session_lock_count();
    bool ok = false;
    irq_state_t f = arch_irq_save();
    for (unsigned i = 0; i < VERIFIED_SLOTS; i++)
        if (verified[i].serial == current_task->serial && verified[i].locks == locks) ok = true;
    arch_irq_restore(f);
    return ok;
}

/* The check, the count of wrong attempts per account and the wait after them are the system's (session_verify);
 * KeyApp keeps none of its own. What this adds is the note of when the password was last shown. */
int keyapp_verify_password(const char *password, int *wait_s)
{
    struct user u;
    if (wait_s) *wait_s = 0;
    int r = user_by_uid(current_task->uid, &u);
    if (r) return r;
    if (user_password_state(u.name) == PW_EMPTY) return KEYAPP_PW_NONE;   /* not an attempt: nothing to guess */
    uint32_t locks = session_lock_count();      /* read first: a lock during the slow check voids it */
    r = session_verify(u.name, password, wait_s);
    if (r == SESSION_PW_WAIT) return KEYAPP_PW_WAIT;
    if (r != SESSION_PW_OK) return KEYAPP_PW_WRONG;
    verified_note(locks);
    return KEYAPP_PW_OK;
}

/* A directory above the vaults: it must be root's and nobody else may add, rename or remove entries in it.
 * Created as 0711: users can walk through it to their own folder but cannot list it. */
static int system_dir(const char *path, bool create)
{
    struct vstat st;
    int r = vfs_stat(path, &st);
    if (r == VE_NOENT) {
        if (!create) return KEYAPP_DIR_MISSING;
        return vfs_mkdir_as(path, 0, 0, 0711);
    }
    if (r) return r;
    return st.type == VT_DIR && st.uid == 0 && !(st.mode & 022) ? 0 : KEYAPP_DIR_UNSAFE;
}

/* Make KEYAPP_ROOT/<uid> for u, as root. The folder is made with its owner and mode under a temporary name,
 * KEYAPP_ROOT/<uid>.new, and only then gets its real one, so whatever interrupts this (a fault, a power cut) never leaves a folder
 * under the real name that the check would refuse. An interrupted attempt leaves at most an empty <uid>.new: the next
 * one removes it. No other name is ever removed. The lock keeps two KeyApps of one user out of each other's
 * temporary folder; it also postpones a kill until it is released (task_nokill_enter). */
static int make_user_dir(const char *dir, const struct user *u)
{
    static struct rmutex making = RMUTEX_INIT;
    PATH_BUF(tmp);
    if (!tmp) return VE_NOMEM;
    struct vstat st;
    ksnprintf(tmp, VPATH_MAX, "%s.new", dir);

    rmutex_lock(&making);
    int r = vfs_stat(dir, &st);
    if (r == VE_NOENT) {                        /* else another KeyApp has just made it: the caller checks it */
        r = vfs_stat(tmp, &st);
        if (!r) r = st.type == VT_DIR ? vfs_remove(tmp) : VE_NOTDIR;
        if (!r || r == VE_NOENT) r = vfs_mkdir_as(tmp, u->uid, u->gid, 0700);
        if (!r) {
            r = vfs_rename(tmp, dir);
            if (r) vfs_remove(tmp);
        }
    }
    rmutex_unlock(&making);
    return r;
}

/* The folder that holds the calling user's vault: writes its path to dir and checks it. The uid is the calling
 * task's, never an argument. This is the one privileged step KeyApp needs (it acts as root while it runs, like
 * the helpers in kernel/users.c), because only root may create entries under / and KEYAPP_ROOT.
 *   create = 0: only check.  create = 1: also create what is missing (/data and KEYAPP_ROOT as root 0711,
 *   KEYAPP_ROOT/<uid> as that user 0700).
 * Nothing that exists is ever changed: a folder with the wrong owner or mode is reported, not repaired.
 * KEYAPP_DIR_OK = ready, KEYAPP_DIR_MISSING = no folder yet (create = 0 only), KEYAPP_DIR_UNSAFE = a folder on
 * the way is not a directory or has the wrong owner or mode, KEYAPP_FILE_UNSAFE = vault.kv is not a file of
 * this user that only the user can access, < 0 = VE_ error. */
int keyapp_vault_dir(char *dir, size_t max, int create)
{
    struct user u;
    struct vstat st;
    PATH_BUF(file);
    if (!file) return VE_NOMEM;
    uint16_t uid = current_task->uid;
    int r = user_by_uid(uid, &u);
    if (r) return r;
    ksnprintf(dir, max, KEYAPP_ROOT "/%u", (unsigned)uid);
    ksnprintf(file, VPATH_MAX, "%s/vault.kv", dir);
    if (create && !may_write(u.name)) return VE_ACCES;      /* locked since the password was verified */

    current_task->uid = 0;
    r = system_dir("/data", create);
    if (!r) r = system_dir(KEYAPP_ROOT, create);
    if (!r) {
        r = vfs_stat(dir, &st);
        if (r == VE_NOENT && create) {
            r = make_user_dir(dir, &u);
            if (!r) r = vfs_stat(dir, &st);
        }
        if (r == VE_NOENT && !create) r = KEYAPP_DIR_MISSING;
        else if (!r && !(st.type == VT_DIR && st.uid == uid && (st.mode & 0777) == 0700)) r = KEYAPP_DIR_UNSAFE;
    }
    if (!r) {
        int f = vfs_stat(file, &st);
        if (!f && !(st.type == VT_FILE && st.uid == uid && !(st.mode & 077))) r = KEYAPP_FILE_UNSAFE;
        else if (f && f != VE_NOENT) r = f;
    }
    current_task->uid = uid;
    return r;
}

/* Destroy the vault of a removed account. Nothing in KeyApp calls this; it exists for account removal
 * (user_secrets_remove below), and what it deletes cannot be recovered, so it is deliberately narrow:
 *   - the caller must be root, and the uid must be 0..65535 and must NOT belong to an existing account
 *     (so a live account's vault, root's included, can never be removed this way);
 *   - the only path it builds is KEYAPP_ROOT/<decimal uid>, which must be a directory (the VFS has no links);
 *   - the folder may hold only the regular files vault.kv and vault.tmp. Anything else and nothing at all is
 *     removed: the folder and its content stay, and VE_NOTEMPTY is returned;
 *   - it removes those two files and then the folder, never KEYAPP_ROOT itself or another uid's folder.
 * 0 = the folder is gone. VE_ACCES = caller is not root, VE_INVAL = bad uid, VE_EXIST = the account still
 * exists, VE_NOENT = no such folder, VE_NOTDIR, VE_NOTEMPTY, or the error of the failing step (a failure after
 * the check can leave the folder with one of its two files). */
int keyapp_vault_remove(int uid)
{
    static const char *const known[] = { "vault.kv", "vault.tmp" };
    PATH_BUF(dir);
    PATH_BUF(path);
    if (!dir || !path) return VE_NOMEM;
    struct user u;
    struct vstat st;
    struct vdirent de;

    if (current_task->uid != 0) return VE_ACCES;
    if (uid < 0 || uid > 0xFFFF) return VE_INVAL;
    if (!user_by_uid((uint16_t)uid, &u)) return VE_EXIST;
    ksnprintf(dir, VPATH_MAX, KEYAPP_ROOT "/%u", (unsigned)uid);

    int r = vfs_stat(dir, &st);
    if (r) return r;
    if (st.type != VT_DIR) return VE_NOTDIR;
    int fd = vfs_opendir(dir);
    if (fd < 0) return fd;
    while ((r = vfs_readdir(fd, &de)) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if (de.type != VT_FILE || (strcmp(de.name, known[0]) && strcmp(de.name, known[1]))) {
            r = VE_NOTEMPTY;
            break;
        }
    }
    vfs_close(fd);
    if (r) return r;

    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        ksnprintf(path, VPATH_MAX, "%s/%s", dir, known[i]);
        r = vfs_remove(path);
        if (r && r != VE_NOENT) return r;
    }
    return vfs_remove(dir);
}

/* The strong definition of the hook account removal calls when the vault is to be deleted with the account
 * (user_delete() with delete_secrets, include/users.h). Without that choice the vault stays on disk as an encrypted orphan. */
#ifndef SECRETS_HOOK_TEST        /* tools/session-test-hooks.c brings a hook of its own to count the calls */
void user_secrets_remove(int uid)
{
    int r = keyapp_vault_remove(uid);
    if (r && r != VE_NOENT) kprintf("keyapp: the vault of uid %d was not removed: %s\n", uid, vfs_strerror(r));
}
#endif
