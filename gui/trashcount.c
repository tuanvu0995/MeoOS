/* trashcount.c - see trashcount.h. Only the Trash of the home volume is counted (docs/system/trash.md, "Layout on
 * disk"): the one that needs no walk over the volumes. */
#include "kernel.h"
#include "dock.h"
#include "session.h"
#include "trashcount.h"
#include "trashinfo.h"
#include "users.h"
#include "vfs.h"
#include <string.h>

#define LOOK_MS 2000

static volatile int items;

static int count(void)
{
    /* one task uses these */
    static char dir[VPATH_MAX], info[VPATH_MAX];
    static struct vdirent de;
    static struct user u;
    if (session_user(&u)) return 0;
    if (trash_dir("/", u.home, true, u.uid, dir, sizeof(dir)) < 0) return 0;
    ksnprintf(info, sizeof(info), "%s/%s", dir, TRASH_INFO_DIR);
    int fd = vfs_opendir(info);
    if (fd < 0) return 0;                               /* nothing was ever trashed */
    size_t tail = strlen(TRASH_INFO_SUFFIX);
    int n = 0;
    while (n < TRASH_FULL && vfs_readdir(fd, &de) == 1) {
        size_t len = strlen(de.name);
        n += len > tail && !strcmp(de.name + len - tail, TRASH_INFO_SUFFIX);
    }
    vfs_close(fd);
    return n;
}

static void watch(void *arg)
{
    (void)arg;
    for (;;) {
        items = count();
        task_sleep(LOOK_MS);
    }
}

void trash_count_start(void) { task_create("trashcount", watch, NULL, 8192, 1, NULL); }

int trash_count_items(void) { return items; }
