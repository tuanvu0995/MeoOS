/* Path buffers (pathbuf.h). Most file system calls need one or two, and the heap is a first-fit list whose search
 * grows with the number of blocks in it, so a few buffers are kept for the next caller. A buffer changes owner
 * with every hand: one that is kept is the kernel's, one that is out is its holder's (heap.c). */
#include "pathbuf.h"

#define PATH_BUFS_KEPT 4            /* 4 KB: what one call with one path holds, the usual case */

static char *kept[PATH_BUFS_KEPT];
static int nkept;
static bool filled;                 /* all at once on first use, so the heap does not change under a leak test */

char *path_buf_get(void)
{
    irq_state_t f = arch_irq_save();
    while (!filled && nkept < PATH_BUFS_KEPT) {
        char *spare = kmalloc_owner(VPATH_MAX, OWNER_KERNEL);
        if (!spare) break;
        kept[nkept++] = spare;
    }
    filled = true;
    char *buf = nkept ? kept[--nkept] : NULL;
    if (buf) heap_set_owner(buf, heap_caller());
    arch_irq_restore(f);
    return buf ? buf : kmalloc(VPATH_MAX);
}

void path_buf_put(char *buf)
{
    if (!buf) return;
    irq_state_t f = arch_irq_save();
    if (nkept < PATH_BUFS_KEPT) {
        heap_set_owner(buf, OWNER_KERNEL);
        kept[nkept++] = buf;
        buf = NULL;
    }
    arch_irq_restore(f);
    kfree(buf);
}
