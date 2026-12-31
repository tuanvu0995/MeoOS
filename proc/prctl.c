/* prctl() (Linux 167), the operations a program needs to start: the thread's name, and settings that hold here
 * without doing anything. What is not listed is -EINVAL, which is how Linux answers for one it does not have.
 *
 * A name set here is what PR_GET_NAME gives back to the same thread. It does not rename the task: the names in
 * /proc are the system's. */
#include "proc.h"
#include "c3os_syscall.h"

#define NAME_BYTES          16

#define L_PR_SET_PDEATHSIG  1       /* a child ends with its parent already */
#define L_PR_GET_DUMPABLE   3       /* there are no core dumps */
#define L_PR_SET_DUMPABLE   4
#define L_PR_SET_NAME       15
#define L_PR_GET_NAME       16
#define L_PR_SET_CHILD_SUBREAPER 36
#define L_PR_CAPBSET_READ   23      /* there are no capabilities: none is in the set */
#define L_PR_SET_NO_NEW_PRIVS 38    /* no program gains rights by being started */
#define L_PR_GET_NO_NEW_PRIVS 39

struct name { uint32_t serial; char text[NAME_BYTES]; };
static struct name *names;          /* by task id; made when a name is first set */

static long set_name(struct proc *p, uint64_t from)
{
    char text[NAME_BYTES] = { 0 };
    long n = strncpy_from_user(p, text, from, sizeof(text));
    if (n == -C3_EFAULT) return n;
    text[NAME_BYTES - 1] = 0;                   /* a longer name is cut, as on Linux */
    if (!names) {
        struct name *table = kmalloc_owner(MAX_SLOTS * sizeof(*table), OWNER_KERNEL);
        if (!table) return -C3_ENOMEM;
        memset(table, 0, MAX_SLOTS * sizeof(*table));
        irq_state_t f = arch_irq_save();
        bool mine = !names;
        if (mine) names = table;
        arch_irq_restore(f);
        if (!mine) kfree(table);
    }
    struct name *slot = &names[current_task->id];
    memcpy(slot->text, text, sizeof(text));
    slot->serial = current_task->serial;
    return 0;
}

static long get_name(struct proc *p, uint64_t to)
{
    char text[NAME_BYTES] = { 0 };
    const struct name *slot = names ? &names[current_task->id] : NULL;
    if (slot && slot->serial == current_task->serial) memcpy(text, slot->text, sizeof(text));
    else strlcpy(text, p->app_id, sizeof(text));
    return copy_to_user(p, to, text, sizeof(text));
}

static long sys_prctl(struct proc *p, const uint64_t *a)
{
    switch (a[0]) {
    case L_PR_SET_NAME:         return set_name(p, a[1]);
    case L_PR_GET_NAME:         return get_name(p, a[1]);
    case L_PR_SET_PDEATHSIG:
    case L_PR_SET_DUMPABLE:     return 0;
    case L_PR_GET_DUMPABLE:     return 0;
    case L_PR_CAPBSET_READ:     return 0;
    case L_PR_SET_NO_NEW_PRIVS: return a[1] == 1 ? 0 : -C3_EINVAL;
    case L_PR_GET_NO_NEW_PRIVS: return 0;
    case L_PR_SET_CHILD_SUBREAPER: return -C3_EINVAL;    /* not here yet: processes have no children to adopt */
    default:                    return -C3_EINVAL;
    }
}
SYSCALL(167, PERM_NONE, sys_prctl);
