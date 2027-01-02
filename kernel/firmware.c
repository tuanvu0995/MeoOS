/* Device firmware from the data partition (include/firmware.h, docs/drivers/firmware.md). */
#include "kernel.h"
#include "firmware.h"
#include "ksync.h"
#include "vfs.h"
#include <string.h>

#define WANTS_MAX 16
#define PATH_LEN  (sizeof(FIRMWARE_DIR) + 1 + FIRMWARE_NAME_MAX + 4)
#define SMALLER(a, b) ((a) < (b) ? (a) : (b))

enum { MISSING, OPTIONAL, LOADED, ADDED };
static const char *const states[] = { "missing", "optional", "loaded", "added" };

/* What drivers asked for since the system started, under `lock`. Copies: a module's strings go when it is lost. */
static struct want {
    char driver[16], device[24], name[FIRMWARE_NAME_MAX];
    uint8_t state;
    uint32_t max;               /* the most the driver takes */
} wants[WANTS_MAX];
static unsigned nwants;
static struct rmutex lock = RMUTEX_INIT;
/* one change of the files at a time: two installs of a name share its ".new" */
static struct rmutex files = RMUTEX_INIT;

static void note(const struct firmware_request *r, size_t max, uint8_t state)
{
    rmutex_lock(&lock);
    struct want *w = NULL;
    for (unsigned i = 0; i < nwants && !w; i++)
        if (!strcmp(wants[i].driver, r->driver) && !strcmp(wants[i].name, r->name)) w = &wants[i];
    if (!w && nwants < WANTS_MAX) {
        w = &wants[nwants++];
        strlcpy(w->driver, r->driver, sizeof(w->driver));
        strlcpy(w->device, r->device, sizeof(w->device));
        strlcpy(w->name, r->name, sizeof(w->name));
    }
    if (w) {
        w->state = state;
        w->max = (uint32_t)SMALLER(max, FIRMWARE_MAX_FILE);
    }
    rmutex_unlock(&lock);
}

/* Every want of `name` moves to state `to`, and an optional one stays optional while the file is not there */
static void changed(const char *name, uint8_t to)
{
    rmutex_lock(&lock);
    for (unsigned i = 0; i < nwants; i++)
        if (!strcmp(wants[i].name, name)) wants[i].state = to;
    rmutex_unlock(&lock);
}

static void path_of(char *path, const char *name)
{
    ksnprintf(path, PATH_LEN, FIRMWARE_DIR "/%s", name);
}

int firmware_load(const struct firmware_request *r, size_t max, int owner, uint8_t **out, size_t *len)
{
    if (!firmware_name_ok(r->name)) return VE_INVAL;
    char path[PATH_LEN];
    path_of(path, r->name);
    struct vstat st;
    int e = vfs_stat(path, &st);
    /* it goes into hardware: only a file that root alone can change */
    if (!e && st.type == VT_FILE && (st.uid || (st.mode & 022))) {
        kprintf("[firmware] %s is not used: it must be root's and writable by nobody else\n", path);
        e = VE_ACCES;
    }
    if (!e) e = vfs_load(path, max, owner, out, len);
    note(r, max, !e ? LOADED : r->optional ? OPTIONAL : MISSING);
    return e;
}

static int save(const char *name, const void *data, size_t len)
{
    char path[PATH_LEN], tmp[PATH_LEN];
    path_of(path, name);
    (void)vfs_mkdir("/data");           /* a fresh disk has none */
    /* the folders of the name, from FIRMWARE_DIR down; VE_EXIST is fine, the create below says what is not */
    for (char *p = path + sizeof("/data"); *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        (void)vfs_mkdir(path);
        *p = '/';
    }
    ksnprintf(tmp, sizeof(tmp), "%s.new", path);
    int fd = vfs_create(tmp, VO_WRITE | VO_CREAT | VO_TRUNC, 0644);
    if (fd < 0) return fd;
    size_t done = 0;
    int e = 0;
    while (done < len && !e) {
        int n = vfs_write(fd, (const uint8_t *)data + done, (uint32_t)(len - done));
        if (n > 0) done += (size_t)n;
        else e = n ? n : VE_NOSPC;
    }
    if (!e) e = vfs_fsync(fd);
    int closed = vfs_close(fd);
    if (!e) e = closed;
    if (!e) e = vfs_rename(tmp, path);
    if (e) {
        (void)vfs_remove(tmp);
        return e;
    }
    changed(name, ADDED);
    return vfs_sync();
}

int firmware_save(const char *name, const void *data, size_t len)
{
    if (!firmware_name_ok(name) || !len || len > firmware_limit(name)) return VE_INVAL;
    rmutex_lock(&files);
    int e = save(name, data, len);
    rmutex_unlock(&files);
    return e;
}

int firmware_delete(const char *name)
{
    if (!firmware_name_ok(name)) return VE_INVAL;
    char path[PATH_LEN];
    path_of(path, name);
    rmutex_lock(&files);
    int e = vfs_remove_type(path, VT_FILE);
    rmutex_unlock(&files);
    if (e) return e;
    changed(name, MISSING);
    return vfs_sync();
}

const char *firmware_wanted(const char *name)
{
    const char *device = NULL;
    rmutex_lock(&lock);
    for (unsigned i = 0; i < nwants && !device; i++)
        if (!strcmp(wants[i].name, name)) device = wants[i].device;
    rmutex_unlock(&lock);
    return device;                      /* entries are never taken out or renamed */
}

size_t firmware_limit(const char *name)
{
    size_t max = FIRMWARE_MAX_FILE;
    rmutex_lock(&lock);
    for (unsigned i = 0; i < nwants; i++)
        if (!strcmp(wants[i].name, name)) max = SMALLER(max, wants[i].max);
    rmutex_unlock(&lock);
    return max;
}

int firmware_proc(char *b, int max)
{
    int n = 0;
    if (max > 0) b[0] = 0;
    rmutex_lock(&lock);
    for (unsigned i = 0; i < nwants && n < max; i++)
        n += ksnprintf(b + n, (size_t)(max - n), "%s %s %s %s\n", states[wants[i].state], wants[i].driver,
                       wants[i].name, wants[i].device);
    rmutex_unlock(&lock);
    return n;
}
