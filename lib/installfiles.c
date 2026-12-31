/* The files of a freshly installed system (include/installfiles.h). The settings are those of a boot stick made
 * with SSH_KEY (tools/pc-data.py). */
#ifdef CONFIG_SENFS
#include "installfiles.h"

#define SSHD_CONFIG "PasswordAuthentication no\nPermitRootLogin prohibit-password\n"
#define SERVICES    "+sshd\n"               /* /etc/services.off: "+name" switches a service on */

static size_t length(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/* The entry 'name' of 'dir', owned by root: a folder, or with 'text' a file that holds it */
static int make(struct senfs *fs, uint64_t dir, const char *name, uint32_t mode, const char *text, int64_t now,
                uint64_t *ino)
{
    struct senfs_attr a = { .mode = (text ? SENFS_S_IFREG : SENFS_S_IFDIR) | mode,
                            .atime = now, .mtime = now, .ctime = now, .btime = now };
    int r = senfs_create(fs, dir, name, length(name), &a, 0, 0, ino);
    return r || !text ? r : senfs_write(fs, *ino, 0, text, length(text));
}

static int files(struct senfs *fs, const char *keys, int64_t now)
{
    uint64_t var, upd, root, ssh, etc, etcssh, ino;
    int r = make(fs, SENFS_ROOT_INO, "var", 0755, 0, now, &var);
    if (!r) r = make(fs, var, "upd", 0755, 0, now, &upd);
    if (r || !keys[0]) return r;
    r = make(fs, SENFS_ROOT_INO, "root", 0700, 0, now, &root);
    if (!r) r = make(fs, root, ".ssh", 0700, 0, now, &ssh);
    if (!r) r = make(fs, ssh, "authorized_keys", 0600, keys, now, &ino);
    if (!r) r = make(fs, SENFS_ROOT_INO, "etc", 0755, 0, now, &etc);
    if (!r) r = make(fs, etc, "ssh", 0755, 0, now, &etcssh);
    if (!r) r = make(fs, etcssh, "sshd_config", 0644, SSHD_CONFIG, now, &ino);
    if (!r) r = make(fs, etc, "services.off", 0644, SERVICES, now, &ino);
    return r;
}

int install_files(const struct senfs_bdev *dev, const struct senfs_mem *mem, const char *keys, int64_t now)
{
    struct senfs_mount_opts o = { .cache_bytes = 256u << 10, .dirty_bytes = 64u << 10 };
    struct senfs *fs;
    int r = senfs_mount(dev, mem, &o, &fs);
    if (r) return r;
    r = senfs_tx_begin(fs);
    if (!r) r = files(fs, keys, now);
    if (!r) r = senfs_tx_commit(fs);
    senfs_unmount(fs);
    return r;
}
#endif
