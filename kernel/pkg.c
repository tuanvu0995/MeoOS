/* Installed apps: verify and unpack .c3pkg files into /data/apps/<id>/, list and remove them (include/pkg.h).
 *
 * A data package (a language, pkg_id_language) goes through the same steps into /data/languages/<id>/ instead
 * (root_of): there is no program in it, so the sandbox, the service manager and the Start menu never hear of it.
 *
 * Install never leaves a half-written or unverified app, whatever happens to the power. The package is read once:
 *   1. the header: every field and bound is checked, then the rules that need no contents
 *      (reserved names, downgrade, free space); nothing has been written yet
 *   2. the contents are unpacked into /data/apps/.staging-<id>/ (hidden, root only, never looked at by the loader)
 *      while the same bytes are hashed; at the end the signature is checked, and the staging directory is deleted
 *      if it does not match. One pass means the bytes that were verified are exactly the bytes that were written.
 *   3. the old version is renamed to .old-<id>, the staging directory to <id> (one atomic rename each), .old-<id> deleted
 * An app installed together with the library it needs: both are unpacked and checked first, then /data/apps/.pair
 * names the two while they are renamed, so a power cut leaves both old versions or both new ones (finish_pair).
 * A system app update (PKG_HF_SYSAPP) takes another way after its header (install_system): it is unpacked into
 * <SYSTEM_DIR>/<SYSAPP_STAGING_NAME><id>, never below /data/apps, and handed to the loader's sysapp_install().
 * A removal renames the app to .trash-<id>, tells the sandbox, then deletes the files. What a power cut or an error left
 * behind is finished at boot (pkg_boot) and before the id is used again (finish_earlier): an .old-<id> without an <id> is
 * renamed back, a removal is completed, the rest deleted. The loader ignores names that start with a dot.
 *
 * Memory while installing: two buffers of IO_BUF bytes (256 KB together) and one file entry, whatever the size of the
 * package: the file entries lie between the contents and are checked one at a time (pkg_scan_*). The package is read
 * and written in pieces of IO_BUF bytes, because the disk is slow per request, not per byte. */
#include "kernel.h"
#include "ksync.h"
#include "vfs.h"
#include "pathbuf.h"
#include "shell.h"
#include "sha256.h"
#include "pkg.h"
#include "alarm.h"
#include "appicon.h"
#include "icons.h"
#include "proc.h"
#include "sandbox.h"
#include "service.h"
#include "session.h"
#include "sysapp.h"
#include "c3os_syscall.h"
#include "notify.h"
#include "monocypher-ed25519.h"
#include "pkg_internal.h"

#define IO_BUF (128u * 1024)
#define PAIR_FILE  PKG_APPS_DIR "/.pair"
#define SIGNER_DIR PKG_APPS_DIR "/.signers"     /* <id>: who signed the removed app whose data may be left */
#define SYSTEM_DIR "/data/system"
#define SYSAPP_STAGING_NAME ".sysapp-"          /* <SYSTEM_DIR>/.sysapp-<id>: a system app update on its way in */
_Static_assert(PKG_FULL_PATH_MAX <= VPATH_MAX, "an installed file must fit the system's path limit");

/* Mutexes, not semaphores: a task killed while it holds one ends only after it has released it. A kill therefore
 * waits for a running install to finish, and never leaves the installer or the Start menu locked. */
static struct rmutex op_lock = RMUTEX_INIT;     /* one install or removal at a time */
static struct rmutex cache_lock = RMUTEX_INIT;
static bool ready;
static uint32_t generation = 1;

static struct pkg_info cache[PKG_MAX_APPS];
static int ncache;
static uint32_t cache_gen;

int pkg_native_arch(void)
{
#if defined(__aarch64__)
    return PKG_ARCH_AARCH64;
#elif defined(__x86_64__)
    return PKG_ARCH_X86_64;
#else
    return 0;
#endif
}

/* Does something of the system answer to this name: a program of the image (any: apps, services such as permd, test
 * programs), a shell command, or a word of the shell? Everything that starts or looks up a program by name finds
 * those first. So no package may have such an id, and one that has it because a system update brought the name is
 * out of use: it is not listed, has no icon and no signer; its files stay until "pkg remove". */
bool pkg_name_taken(const char *id)
{
    return sysimg_find(id) || shell_find_cmd(id) || shell_word_reserved(id);
}

static int stop_app(const char *id)
{
    for (int tries = 0; tries < 50; tries++) {
        uint32_t serial;
        int pid = proc_find_app(id, &serial);
        if (pid < 0) return PKG_OK;
        task_kill_serial(pid, serial);          /* it may have ended meanwhile: never a later task in its slot */
        task_sleep(20);
    }
    return PKG_E_RUNNING;
}

/* ---- small helpers ---- */
/* The folder that holds the package of this id */
static const char *root_of(const char *id) { return pkg_id_language(id) ? PKG_LANG_DIR : PKG_APPS_DIR; }

static void app_path(char *out, const char *prefix, const char *id)
{
    ksnprintf(out, VPATH_MAX, "%s/%s%s", root_of(id), prefix, id);
}

static bool is_dir(const char *path)
{
    struct vstat st;
    return vfs_stat(path, &st) == 0 && st.type == VT_DIR;
}

/* Delete a file or a whole directory. Entries are removed one at a time, so no directory stays open while the
 * walk goes deeper (the system has few file descriptors). */
static int rm_tree(const char *path, int depth)
{
    struct vstat st;
    if (vfs_stat(path, &st)) return 0;
    if (st.type != VT_DIR) return vfs_remove(path);
    if (depth > PKG_DEPTH_MAX + 2) return VE_INVAL;
    char *sub = kmalloc(VPATH_MAX);
    struct vdirent *de = kmalloc(sizeof(*de));
    int r = sub && de ? 0 : VE_NOMEM;
    while (!r) {
        int d = vfs_opendir(path), got = 0;
        if (d < 0) { r = d; break; }
        while ((got = vfs_readdir(d, de)) == 1 && (!strcmp(de->name, ".") || !strcmp(de->name, ".."))) { }
        vfs_close(d);
        if (got != 1) break;
        ksnprintf(sub, VPATH_MAX, "%s/%s", path, de->name);
        r = rm_tree(sub, depth + 1);
    }
    kfree(sub); kfree(de);
    return r ? r : vfs_remove(path);
}

static int read_full(int fd, void *buf, uint32_t n)
{
    uint32_t got = 0;
    while (got < n) {
        int r = vfs_read(fd, (uint8_t *)buf + got, n - got);
        if (r <= 0) return -1;
        got += (uint32_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        int r = vfs_write(fd, (const uint8_t *)buf + done, n - done);
        if (r <= 0) return r == VE_NOSPC ? PKG_E_SPACE : PKG_E_IO;
        done += (uint32_t)r;
    }
    return 0;
}

void pkg_key_fingerprint(const uint8_t pub[32], char out[17])
{
    struct sha256 s;
    uint8_t d[32];
    sha256_init(&s); sha256_update(&s, pub, 32); sha256_final(&s, d);
    for (int i = 0; i < 8; i++) ksnprintf(out + 2 * i, 3, "%02x", d[i]);
}

static int read_info(const char *id, struct pkg_info *out)
{
    struct pkg_meta m;
    int r = pkg_read_meta(id, &m);
    if (!r) *out = m.info;
    return r;
}

/* ---- the list of installed apps, cached in memory ---- */
static void cache_refresh(void)                                 /* call with cache_lock held */
{
    if (cache_gen == generation) return;
    uint32_t gen = generation;
    struct vdirent *de = kmalloc(sizeof(*de));
    int n = 0, d = de ? vfs_opendir(PKG_APPS_DIR) : -1;
    while (d >= 0 && n < PKG_MAX_APPS && vfs_readdir(d, de) == 1) {
        if (de->type != VT_DIR || de->name[0] == '.' || !pkg_id_ok(de->name) || pkg_id_reserved(de->name) ||
            pkg_id_language(de->name) || pkg_name_taken(de->name)) continue;
        if (read_info(de->name, &cache[n]) == PKG_OK) n++;
    }
    if (d >= 0) vfs_close(d);
    kfree(de);
    for (int i = 1; i < n; i++) {                               /* by display name: the directory order is arbitrary */
        struct pkg_info t = cache[i];
        int j = i;
        for (; j > 0 && strcmp(cache[j - 1].name, t.name) > 0; j--) cache[j] = cache[j - 1];
        cache[j] = t;
    }
    ncache = n;
    cache_gen = gen;
}

int pkg_list(int index, struct pkg_info *out)
{
    if (!ready) return PKG_E_NOTFOUND;
    int r = PKG_E_NOTFOUND;
    rmutex_lock(&cache_lock);
    cache_refresh();
    if (index >= 0 && index < ncache) { *out = cache[index]; r = PKG_OK; }
    rmutex_unlock(&cache_lock);
    return r;
}

int pkg_info(const char *id, struct pkg_info *out)
{
    if (!ready || !pkg_id_ok(id)) return PKG_E_NOTFOUND;
    const struct sysapp *sa = sysimg_find(id);
    if (!sa) return pkg_name_taken(id) ? PKG_E_NOTFOUND : read_info(id, out);
    memset(out, 0, sizeof(*out));                               /* part of the system: its version, and no signing key */
    strlcpy(out->id, id, sizeof(out->id));
    const char *name = pkg_system_app_name(id);
    if (name) strlcpy(out->name, name, sizeof(out->name));
    strlcpy(out->version, C3OS_VERSION, sizeof(out->version));
    out->vcode = pkg_parse_version(C3OS_VERSION);
    /* updated on its own: the version a start takes now, which an update is compared with, also while that is the
     * image's copy */
    uint32_t factory, running;
    if (!pkg_sysapp_versions(id, &factory, &running) && running) {
        out->vcode = running;
        ksnprintf(out->version, sizeof(out->version), "%u.%u.%u", (unsigned)(running >> 20),
                  (unsigned)(running >> 10 & 1023), (unsigned)(running & 1023));
    }
    out->size = (uint32_t)(sa->end - sa->start);
    out->vendor = 1;
    return PKG_OK;
}

int pkg_icon(const char *id, uint8_t *icon)
{
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    struct pkg_info info;
    if (!ready || !pkg_id_ok(id)) return PKG_E_NOTFOUND;
    if (pkg_name_taken(id) || read_info(id, &info) != PKG_OK) {     /* not a package: perhaps an app of the system */
        const void *own = appicon_builtin(id);
        if (own) memcpy(icon, own, APPICON_BYTES);
        return own ? PKG_OK : PKG_E_NOTFOUND;
    }
    ksnprintf(path, VPATH_MAX, "%s/%s/%s", PKG_APPS_DIR, id, PKG_ICON_NAME);
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return PKG_E_NOTFOUND;                          /* a package without an icon never gets a built-in one */
    memset(icon, 0, APPICON_BYTES);                             /* a format 2 file is shorter than the buffer */
    int n = 0, r;
    while (n < APPICON_BYTES && (r = vfs_read(fd, icon + n, APPICON_BYTES - (uint32_t)n)) > 0) n += r;
    vfs_close(fd);
    return appicon_check(icon, (size_t)n) ? PKG_E_NOTFOUND : PKG_OK;
}

/* The key itself decides, not the class noted in pkg.info: a vendor key that a newer system no longer trusts gives
 * no rights any more. */
bool pkg_signer_is_vendor(const char *id)
{
    struct pkg_meta m;
    char fp[sizeof(m.info.key)];
    if (!pkg_id_ok(id) || pkg_id_language(id) || pkg_name_taken(id) || pkg_read_meta(id, &m) != PKG_OK) return false;
    for (int i = 0; i < pkg_key_count; i++) {
        if (!pkg_keys[i].vendor) continue;
        pkg_key_fingerprint(pkg_keys[i].pub, fp);
        if (m.has_signer ? !memcmp(m.signer, pkg_keys[i].pub, 32) : !strcmp(fp, m.info.key)) return true;
    }
    return false;
}

uint32_t pkg_generation(void) { return generation; }

/* Start menu: a private copy, so the strings handed out stay put while the display server draws them */
int pkg_menu_item(int index, struct pkg_menu_item *out)
{
    static struct pkg_info menu[PKG_MAX_APPS];
    static int nmenu;
    static uint32_t menu_gen;
    static uint8_t *icons[PKG_MAX_APPS];                        /* made when needed, then kept for the next list */
    static bool has_icon[PKG_MAX_APPS], command_line[PKG_MAX_APPS];
    static struct pkg_meta meta;
    if (menu_gen != generation) {
        uint32_t gen = generation;
        nmenu = 0;
        for (int i = 0; nmenu < PKG_MAX_APPS && pkg_list(i, &menu[nmenu]) == PKG_OK; i++) {
            if (menu[nmenu].library) continue;                  /* nothing to start */
            uint8_t **ic = &icons[nmenu];
            if (menu[nmenu].icon && !*ic) *ic = kmalloc_owner(APPICON_BYTES, OWNER_KERNEL);
            has_icon[nmenu] = menu[nmenu].icon && *ic && pkg_icon(menu[nmenu].id, *ic) == PKG_OK;
            command_line[nmenu] = !pkg_read_meta(menu[nmenu].id, &meta) && meta.command_line;
            nmenu++;
        }
        menu_gen = gen;
    }
    if (index < 0 || index >= nmenu) return -1;
    out->label = menu[index].name;
    out->cmd = menu[index].id;                                  /* the shell runs an installed app by its id */
    out->icon = has_icon[index] ? icons[index] : NULL;
    out->command_line = command_line[index];
    return 0;
}

/* ---- an install, update or removal that did not finish ----
 * Each step below may be repeated as often as it takes, and a directory is only deleted when its work is done. */

static void signer_path(char *path, const char *id) { ksnprintf(path, VPATH_MAX, "%s/%s", SIGNER_DIR, id); }

/* A removed app may leave data behind (pkg remove without --purge): note whose it is, from the record in
 * .trash-<id>. 0, also when there is no record left to read. */
static int remember_signer(const char *id)
{
    struct pkg_meta m;
    char folder[sizeof(PKG_TRASH) + PKG_ID_MAX], hex[65];
    PATH_BUF(path);
    if (!path) return VE_NOMEM;
    ksnprintf(folder, sizeof(folder), "%s%s", PKG_TRASH, id);
    if (pkg_read_meta_at(folder, id, &m) || !m.has_signer || m.deps.abi) return 0;
    pkg_key_hex(m.signer, hex);
    signer_path(path, id);
    int made = vfs_mkdir(SIGNER_DIR);
    if (made && made != VE_EXIST) return VE_INVAL;
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return VE_INVAL;
    int r = write_full(fd, hex, 64);
    return vfs_close(fd) < 0 || r ? VE_INVAL : 0;
}

/* Before id is installed for a signer who is not known to be the one that left data there: nothing of the data,
 * the grants or the notification switch of an earlier app of the name may pass to it. The data is set aside, not
 * deleted (sbx_appdata_retire). */
static int separate_data(const struct pkg_meta *m)
{
    const char *id = m->info.id;
    char hex[65];
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    uint8_t left[32];
    signer_path(path, id);
    int fd = vfs_open(path, VO_READ);
    if (fd >= 0) {
        bool same = !read_full(fd, hex, 64);
        vfs_close(fd);
        hex[64] = 0;
        if (same && pkg_key_parse(hex, left) && !memcmp(left, m->signer, 32)) return PKG_OK;
    }
    if (sbx_appdata_retire(id)) return PKG_E_IO;
    notify_set_muted(id, false, false);
    return PKG_OK;
}

/* The app was renamed to .trash-<id>: tell everyone who keeps something under its id, then delete the files. */
static int finish_removal(const char *id)
{
    PATH_BUF(trash);
    if (!trash) return VE_NOMEM;
    struct vstat st;
    app_path(trash, PKG_TRASH, id);
    int r = vfs_stat(trash, &st);
    if (r) return r == VE_NOENT ? 0 : r;
    bool data = pkg_id_language(id);                            /* it never ran: nothing is kept under its name */
    if (!data && remember_signer(id)) return VE_INVAL;          /* .trash-<id> stays, so we try again */
    if (!data) alarm_app_removed(id);                           /* the package's alarms only, never a system program's */
    if (!data && !sysimg_find(id)) {                            /* a name of the system: its permissions are not the package's */
        svc_pkg_removed(id);
        r = pkg_removed(id);
        if (r) return r;                                        /* the grants are not saved: .trash-<id> stays, so we try again */
    }
    return rm_tree(trash, 0);
}

/* .old-<id>: the previous version, if the new one never got its name, or else a leftover. .staging-<id>: never complete. */
static int finish_update(const char *id)
{
    PATH_BUF(final);
    PATH_BUF(left);
    if (!final || !left) return VE_NOMEM;
    struct vstat st;
    app_path(final, "", id);
    app_path(left, PKG_OLD, id);
    int r = vfs_stat(left, &st);
    if (!r) {
        r = vfs_stat(final, &st);
        if (r == VE_NOENT) {
            r = vfs_rename(left, final);
            if (!r) {
                generation++;                                   /* it is back in the list */
                kprintf("[pkg] interrupted update of %s: previous version restored\n", id);
            }
        } else if (!r) {
            r = rm_tree(left, 0);
        }
    } else if (r == VE_NOENT) {
        r = 0;
    }
    if (r) return r;
    app_path(left, PKG_STAGING, id);
    return rm_tree(left, 0);
}

/* Give a staged version its name; the one installed moves to .old-<id>. Nothing to do if it has moved already. */
static int swap_in(const char *id)
{
    PATH_BUF(final);
    PATH_BUF(staging);
    PATH_BUF(old);
    if (!final || !staging || !old) return PKG_E_NOMEM;
    struct vstat st;
    app_path(final, "", id);
    app_path(staging, PKG_STAGING, id);
    app_path(old, PKG_OLD, id);
    int r = vfs_stat(staging, &st);
    if (r) return r == VE_NOENT ? 0 : r;
    if (is_dir(final) && vfs_rename(final, old)) return PKG_E_IO;
    if (vfs_rename(staging, final)) return PKG_E_IO;
    generation++;
    return 0;
}

/* An install of an app with its library that stopped between the renames: do the ones that are missing. The file
 * exists only while both staged versions are complete and on the disk. */
static int finish_pair(bool left_over)
{
    char text[2 * PKG_ID_MAX + 2];
    int fd = vfs_open(PAIR_FILE, VO_READ);
    if (fd < 0) return fd == VE_NOENT ? 0 : PKG_E_IO;
    int n = vfs_read(fd, text, sizeof(text) - 1);
    vfs_close(fd);
    if (n < 0) return PKG_E_IO;
    text[n] = 0;
    for (char *line = text, *end; (end = strchr(line, '\n')) != NULL; line = end + 1) {
        *end = 0;
        if (pkg_id_ok(line) && swap_in(line)) return PKG_E_IO;
    }
    if (left_over) kprintf("[pkg] finished an install of an app with its library\n");
    return vfs_remove(PAIR_FILE) || vfs_sync() ? PKG_E_IO : 0;
}

/* Before an id is used again: nothing of an earlier app may be left that a new one could inherit. */
static int finish_earlier(const char *id)
{
    return finish_pair(true) || finish_update(id) || finish_removal(id) ? PKG_E_IO : PKG_OK;
}

static void count_user(const struct pkg_meta *m, const struct pkg_dep *d, void *ctx)
{
    (void)m; (void)d;
    ++*(int *)ctx;
}

/* Remove the libraries that came with an app and that no installed app lists any more. */
static void remove_orphans(struct vdirent *de)
{
    for (int pass = 0; pass < PKG_MAX_APPS; pass++) {           /* one at a time: the directory changes meanwhile */
        struct pkg_meta m;
        char found[PKG_ID_MAX] = "";
        PATH_BUF(final);
        PATH_BUF(trash);
        if (!final || !trash) return;
        int d = vfs_opendir(PKG_APPS_DIR);
        if (d < 0) return;
        while (!found[0] && vfs_readdir(d, de) == 1) {
            int users = 0;
            if (de->type != VT_DIR || de->name[0] == '.' || !pkg_id_ok(de->name) || pkg_read_meta(de->name, &m)) continue;
            if (m.deps.abi && m.automatic && pkg_each_user(de->name, count_user, &users) && !users)
                strlcpy(found, de->name, sizeof(found));
        }
        vfs_close(d);
        if (!found[0]) return;
        app_path(final, "", found);
        app_path(trash, PKG_TRASH, found);
        if (finish_update(found) || vfs_rename(final, trash) || finish_removal(found)) return;
        generation++;
        kprintf("[pkg] removed %s: no app needs it any more\n", found);
    }
}

/* Finish the work of one kind for every app that has a directory with that prefix */
static void finish_all(const char *root, const char *prefix, int (*finish)(const char *id), struct vdirent *de)
{
    size_t n = strlen(prefix);
    for (int pass = 0; pass < 2 * PKG_MAX_APPS; pass++) {       /* one at a time: the directory changes meanwhile */
        int d = vfs_opendir(root), got = 0;
        if (d < 0) return;
        while ((got = vfs_readdir(d, de)) == 1 && strncmp(de->name, prefix, n)) { }
        vfs_close(d);
        if (got != 1) return;
        PATH_BUF(path);
        if (!path) return;
        ksnprintf(path, VPATH_MAX, "%s/%s", root, de->name);
        /* only an id that lives in this folder: finish() looks for it where root_of() says */
        const char *id = de->name + n;
        int r = pkg_id_ok(id) && !strcmp(root_of(id), root) ? finish(id) : rm_tree(path, 0);
        if (r) { kprintf("[pkg] cleanup of %s failed (%d)\n", path, r); return; }
        kprintf("[pkg] finished with leftover %s\n", path);
    }
}

/* A system app update that was cut off before the loader took it: never complete, or refused. */
static void clear_system_staging(struct vdirent *de)
{
    size_t n = strlen(SYSAPP_STAGING_NAME);
    for (;;) {
        int d = vfs_opendir(SYSTEM_DIR), got = 0;
        if (d < 0) return;
        while ((got = vfs_readdir(d, de)) == 1 && strncmp(de->name, SYSAPP_STAGING_NAME, n)) { }
        vfs_close(d);
        if (got != 1) return;
        PATH_BUF(path);
        if (!path) return;
        ksnprintf(path, VPATH_MAX, "%s/%s", SYSTEM_DIR, de->name);
        if (rm_tree(path, 0)) return;
    }
}

/* Runs before any program is started (kernel/init.c) */
void pkg_boot(void)
{
    ready = true;
    pkg_codecs_boot();
    struct vdirent *de = kmalloc(sizeof(*de));
    if (!de) return;
    clear_system_staging(de);
    /* updates first: the first removal makes the sandbox read which apps are there. A pair before the rest: its
     * staging folders are complete and must not be taken for leftovers. */
    if (finish_pair(true)) {
        kprintf("[pkg] an install of two packages could not be finished\n");
        kfree(de);
        return;
    }
    vfs_remove(PAIR_FILE ".tmp");
    static const char *const roots[] = { PKG_APPS_DIR, PKG_LANG_DIR };
    for (int i = 0; i < 2; i++) finish_all(roots[i], PKG_OLD, finish_update, de);
    for (int i = 0; i < 2; i++) finish_all(roots[i], PKG_STAGING, finish_update, de);
    for (int i = 0; i < 2; i++) finish_all(roots[i], PKG_TRASH, finish_removal, de);
    remove_orphans(de);
    /* a system update may have brought a program or command with the name of a package */
    int d = vfs_opendir(PKG_APPS_DIR);
    while (d >= 0 && vfs_readdir(d, de) == 1)
        if (de->type == VT_DIR && pkg_id_ok(de->name) && pkg_name_taken(de->name))
            kprintf("[pkg] %s is not used: the system has something of that name (its files stay until: pkg remove %s)\n", de->name, de->name);
    if (d >= 0) vfs_close(d);
    kfree(de);
    generation++;
}

/* ---- background tasks (include/service.h: the service manager runs them) ---- */
static int read_tasks(const char *dir, struct pkg_task t[PKG_TASKS_MAX])
{
    char text[PKG_TASKS_BYTES + 1];
    PATH_BUF(path);
    if (!path) return -1;
    ksnprintf(path, VPATH_MAX, "%s/%s", dir, PKG_TASKS_NAME);
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return fd == VE_NOENT ? 0 : -1;
    int n = vfs_read(fd, text, sizeof(text));
    vfs_close(fd);
    return n < 0 || n > PKG_TASKS_BYTES ? -1 : pkg_parse_tasks(text, (size_t)n, t);
}

int pkg_tasks(const char *id, struct pkg_task *out, int max)
{
    struct pkg_info info;
    struct pkg_task t[PKG_TASKS_MAX];
    PATH_BUF(dir);
    if (!dir) return 0;
    if (!ready || !pkg_id_ok(id) || pkg_id_language(id) || pkg_name_taken(id) || read_info(id, &info) != PKG_OK) return 0;
    app_path(dir, "", id);
    int n = read_tasks(dir, t);
    if (n > max) n = max;
    if (n > 0) memcpy(out, t, (size_t)n * sizeof(*out));
    return n > 0 ? n : 0;
}

/* The tasks of a staged package: a well-formed list, of programs of the package, in an app that declares the
 * permission to run in the background, and for which the service table has room. */
static int check_tasks(const char *staging, const char *id, uint32_t request)
{
    struct pkg_task t[PKG_TASKS_MAX];
    int n = read_tasks(staging, t);
    if (n <= 0) return n ? PKG_E_TASKS : PKG_OK;
    if (!(request & SBX_BIT(SBX_BACKGROUND))) return PKG_E_TASKS;
    for (int i = 0; i < n; i++) {
        PATH_BUF(path);
        if (!path) return PKG_E_NOMEM;
        uint8_t head[20];
        ksnprintf(path, VPATH_MAX, "%s/%s", staging, t[i].exec);
        int fd = vfs_open(path, VO_READ);
        if (fd < 0) return PKG_E_TASKS;
        int r = read_full(fd, head, sizeof(head));
        vfs_close(fd);
        if (r || pkg_check_elf(head, sizeof(head), pkg_native_arch(), false)) return PKG_E_TASKS;
    }
    return n > svc_pkg_room(id) ? PKG_E_TASKS_FULL : PKG_OK;
}

/* ---- install ---- */
struct inst {
    int fd;
    struct pkg_header h;
    struct pkg_scan scan;
    uint8_t *raw;                       /* IO_BUF bytes read from the package, raw[pos..len) not used yet */
    uint32_t pos, len;
    uint8_t *buf;                       /* IO_BUF bytes: the piece being checked and written */
    uint8_t *icon;                      /* where the caller wants the package's icon, or NULL */
    struct pkg_progress *progress;      /* of a background job, or NULL */
    struct sha256 sha;                  /* of everything used so far */
    struct sha256 record;               /* of app.sys, in a system app update */
    uint32_t record_version;            /* the version it says */
    struct pkg_meta meta;                   /* what will be written to pkg.info */
    char deps_text[PKG_DEPS_BYTES];     /* app.deps, read with the header */
    uint32_t deps_len;
    const char *repo;                   /* installing from this added repository, or NULL */
    const uint8_t *approved;            /* pkg_file_digest() of what an administrator approved, or NULL */
    uint8_t signer[32];                 /* the key whose signature was found good */
    bool vendor_key;
};

/* The next n bytes of the package. The file is read in whole buffers from its start, so every request to the
 * disk is large and aligned, whatever the sizes of the files inside. */
static int pull(struct inst *in, void *dst, uint32_t n)
{
    uint8_t *d = dst;
    while (n) {
        if (in->pos == in->len) {
            int r = vfs_read(in->fd, in->raw, IO_BUF);
            if (r <= 0) return -1;
            in->pos = 0; in->len = (uint32_t)r;
        }
        uint32_t c = in->len - in->pos < n ? in->len - in->pos : n;
        memcpy(d, in->raw + in->pos, c);
        in->pos += c; d += c; n -= c;
        if (in->progress) in->progress->done += c;
    }
    return 0;
}

/* Make the directories a file path needs below root ("res/img/a.png": root/res, root/res/img). Those of the
 * entry before (prev) exist already. */
static int make_parents(const char *root, const char *rel, const char *prev)
{
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    for (const char *p = rel; (p = strchr(p, '/')) != NULL; p++) {
        size_t n = strlen(root), part = (size_t)(p - rel);
        if (n + 1 + part >= VPATH_MAX) return PKG_E_PATH;
        if (!strncmp(rel, prev, part + 1)) continue;
        memcpy(path, root, n); path[n] = '/';
        memcpy(path + n + 1, rel, part); path[n + 1 + part] = 0;      /* (ksnprintf has no "%.*s") */
        int r = vfs_mkdir(path);
        if (r && r != VE_EXIST) return r == VE_NOSPC ? PKG_E_SPACE : PKG_E_IO;
    }
    return 0;
}

/* Open the package and check the header. Nothing is written. The hash starts with the header. fd >= 0: the file is
 * open already, at its start; it is closed with the rest. */
static int open_pkg(struct inst *in, const char *path, int fd)
{
    struct vstat st;
    int r;
    in->fd = fd;
    if (fd < 0) {
        if (vfs_stat(path, &st) || st.type != VT_FILE) return PKG_E_IO;
        in->fd = vfs_open(path, VO_READ);
    }
    if (in->fd < 0 || vfs_fstat(in->fd, &st) || st.type != VT_FILE) return PKG_E_IO;
    if (st.size < sizeof(in->h) + PKG_SIG_LEN || pull(in, &in->h, sizeof(in->h))) return PKG_E_FORMAT;
    if ((r = pkg_check_header(&in->h, st.size, pkg_native_arch())) != PKG_OK) return r;
    sha256_init(&in->sha);
    sha256_init(&in->record);
    sha256_update(&in->sha, &in->h, sizeof(in->h));
    pkg_scan_init(&in->scan, &in->h);
    struct pkg_info *info = &in->meta.info;
    strlcpy(info->id, in->h.id, sizeof(info->id));
    strlcpy(info->name, in->h.name, sizeof(info->name));
    strlcpy(info->version, in->h.version, sizeof(info->version));
    strlcpy(info->glyph, in->h.glyph, sizeof(info->glyph));
    info->vcode = in->h.vcode; info->color = in->h.color;
    info->size = in->h.total_size - (uint32_t)sizeof(in->h) - PKG_SIG_LEN - (uint32_t)in->h.nfiles * sizeof(struct pkg_file);
    if (!(in->h.flags & PKG_HF_DEPS)) return PKG_OK;
    struct pkg_file f;                  /* what it is or needs, known before anything else is read */
    if (pull(in, &f, sizeof(f))) return PKG_E_IO;
    if ((r = pkg_scan_entry(&in->scan, &f)) != PKG_OK) return r;
    if (pull(in, in->deps_text, f.size)) return PKG_E_IO;
    in->deps_len = f.size;
    sha256_update(&in->sha, &f, sizeof(f));
    sha256_update(&in->sha, in->deps_text, f.size);
    r = pkg_scan_deps(&in->scan, in->deps_text, in->deps_len, &in->meta.deps);
    info->library = in->meta.deps.abi != 0;
    return r;
}

/* Which key signed this digest? A trusted one of the system, or, for a package from an added repository, a signer
 * of its record and nothing else. 0 with in->signer filled in, or -1. */
static int verify(struct inst *in, const uint8_t digest[32], const uint8_t sig[PKG_SIG_LEN])
{
    uint8_t msg[sizeof(PKG_SIGN_PURPOSE) + 32];
    memcpy(msg, PKG_SIGN_PURPOSE, sizeof(PKG_SIGN_PURPOSE));    /* the text and its zero byte */
    memcpy(msg + sizeof(PKG_SIGN_PURPOSE), digest, 32);
    if (in->repo) {
        uint8_t signer[PKG_REPO_SIGNERS][32];
        int n = pkg_repo_signers(in->repo, signer);
        for (int i = 0; i < n; i++)
            if (!crypto_ed25519_check(sig, signer[i], msg, sizeof(msg))) {
                memcpy(in->signer, signer[i], 32);
                in->vendor_key = false;                         /* never the vendor's, whatever it says */
                return 0;
            }
        return -1;
    }
    for (int i = 0; i < pkg_key_count; i++)
        if (!crypto_ed25519_check(sig, pkg_keys[i].pub, msg, sizeof(msg))) {
            memcpy(in->signer, pkg_keys[i].pub, 32);
            in->vendor_key = pkg_keys[i].vendor;
            return 0;
        }
    return -1;
}

/* One file: its bytes are hashed and, if out >= 0, written. size was checked against the package. */
static int stream_file(struct inst *in, const struct pkg_file *f, int out)
{
    bool exec = !strcmp(f->path, PKG_EXEC_NAME), helper = pkg_is_helper(f->path), icon = !strcmp(f->path, PKG_ICON_NAME);
    int r = PKG_OK;
    for (uint32_t left = f->size, first = 1; left && !r; first = 0) {
        uint32_t n = left < IO_BUF ? left : IO_BUF;
        if (pull(in, in->buf, n)) return PKG_E_IO;
        /* data is never run; refusing a program in its place costs four bytes of comparing */
        if (in->scan.data && first && n >= 4 && !memcmp(in->buf, "\177ELF", 4)) r = PKG_E_DATA;
        if ((exec || helper) && first) {
            r = pkg_check_elf(in->buf, n, pkg_native_arch(), helper);
            if (helper && r == PKG_E_EXEC) r = PKG_E_HELPER;
        }
        if (icon) {                                             /* its size is fixed and below IO_BUF: one piece */
            if (appicon_check(in->buf, n)) r = PKG_E_ICON;
            else if (in->icon) {
                memset(in->icon, 0, APPICON_BYTES);
                memcpy(in->icon, in->buf, n);
            }
        }
        sha256_update(&in->sha, in->buf, n);
        if (in->scan.sysapp && !strcmp(f->path, PKG_SYSAPP_RECORD)) {
            if (first) memcpy(&in->record_version, in->buf + PKG_SYSAPP_VERSION_AT, 4);  /* RECORD_MIN <= n */
            sha256_update(&in->record, in->buf, n);
        }
        if (!r && out >= 0) r = write_full(out, in->buf, n);
        left -= n;
    }
    return r;
}

/* Read the files once, front to back: every entry is checked before anything of it is written, every byte is hashed
 * and, if dest is given, written below dest (the hash covers exactly the bytes that were written). Then the signature
 * is checked against the trusted keys. info->icon is set if there is an icon. Returns PKG_OK with the signing key
 * in in->signer, or PKG_E_*. The caller deletes dest on any error. */
static int stream(struct inst *in, const char *dest)
{
    struct pkg_info *info = &in->meta.info;
    int r = PKG_OK, first = 0;
    if (in->h.flags & PKG_HF_DEPS) {    /* the first entry was read with the header */
        first = 1;
        if (dest) {
            PATH_BUF(to);
            if (!to) return PKG_E_NOMEM;
            ksnprintf(to, VPATH_MAX, "%s/%s", dest, PKG_DEPS_NAME);
            int out = vfs_open(to, VO_WRITE | VO_CREAT | VO_TRUNC);
            if (out < 0) return out == VE_NOSPC ? PKG_E_SPACE : PKG_E_IO;
            r = write_full(out, in->deps_text, in->deps_len);
            if (vfs_close(out) < 0 && !r) r = PKG_E_IO;
        }
    }
    for (int i = first; i < in->h.nfiles && !r; i++) {
        struct pkg_file f;
        char prev[PKG_PATH_MAX];
        memcpy(prev, in->scan.prev, sizeof(prev));
        if (pull(in, &f, sizeof(f))) { r = PKG_E_IO; break; }
        if ((r = pkg_scan_entry(&in->scan, &f)) != PKG_OK) break;
        sha256_update(&in->sha, &f, sizeof(f));
        if (!strcmp(f.path, PKG_ICON_NAME)) info->icon = 1;
        int out = -1;
        if (dest) {
            PATH_BUF(to);
            if (!to) return PKG_E_NOMEM;
            if ((r = make_parents(dest, f.path, prev)) != PKG_OK) break;
            ksnprintf(to, VPATH_MAX, "%s/%s", dest, f.path);
            out = vfs_open(to, VO_WRITE | VO_CREAT | VO_TRUNC);
            if (out < 0) { r = out == VE_NOSPC ? PKG_E_SPACE : PKG_E_IO; break; }
        }
        r = stream_file(in, &f, out);
        if (out >= 0 && vfs_close(out) < 0 && !r) r = PKG_E_IO;  /* a failed close is a failed write */
    }
    if (!r) r = pkg_scan_end(&in->scan);
    if (!r && in->scan.sysapp && in->record_version != in->h.vcode) r = PKG_E_FORMAT;
    if (r) return r;
    uint8_t sig[PKG_SIG_LEN], digest[32];
    if (pull(in, sig, sizeof(sig))) return PKG_E_IO;
    sha256_final(&in->sha, digest);
    if (in->approved) {                 /* the file may have changed since the administrator saw it */
        uint8_t is[32];
        pkg_file_digest(&in->h, sig, is);
        if (memcmp(is, in->approved, sizeof(is))) return PKG_E_PERM;
    }
    return verify(in, digest, sig) ? PKG_E_SIGNATURE : PKG_OK;
}

/* The signature is good: note who signed, and check that this signer may publish this package. old is the installed
 * version, or NULL. An app keeps its publisher, that is the key that signed it, until it is removed: permission grants
 * and the app's data must never pass to somebody else. --force does not change that. */
static int accept_signer(struct inst *in, const struct pkg_meta *old)
{
    struct pkg_meta *m = &in->meta;
    struct pkg_info *info = &m->info;
    pkg_key_fingerprint(in->signer, info->key);
    info->vendor = in->vendor_key;
    memcpy(m->signer, in->signer, 32);
    m->has_signer = true;
    if (in->repo) {
        if (old && strcmp(old->repo, in->repo)) return PKG_E_SOURCE;    /* one app, one repository */
        strlcpy(m->repo, in->repo, sizeof(m->repo));
    } else if (old) {
        strlcpy(m->repo, old->repo, sizeof(m->repo));
    }
    if ((pkg_id_vendor_only(info->id) || pkg_id_language(info->id)) && !info->vendor) return PKG_E_SIGNER;
    if (!info->vendor && pkg_looks_like_system(info->id, info->name)) return PKG_E_LOOKALIKE;
    if (m->deps.abi && !info->vendor) return PKG_E_LIBRARY;
    if (!old) return PKG_OK;
    bool same = old->has_signer ? !memcmp(old->signer, m->signer, 32) : !strcmp(old->info.key, info->key);
    return same ? PKG_OK : PKG_E_SIGNER;
}

/* The sandbox reads the permissions the unpacked program declares, and refuses those only the vendor's apps may have.
 * Whatever it answers other than 0 is a refusal. */
static int check_manifest(const char *staging, bool vendor, uint32_t *request)
{
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    ksnprintf(path, VPATH_MAX, "%s/%s", staging, PKG_EXEC_NAME);
    int r = pkg_install_check(path, vendor, request);
    switch (r) {
    case 0:          return PKG_OK;
    case -C3_EACCES: return PKG_E_RESTRICTED;
    case -C3_EIO:    return PKG_E_EXEC;                         /* unreadable, cut short or not a program */
    default:         return PKG_E_MANIFEST;
    }
}

static void close_pkg(struct inst *in) { if (in->fd >= 0) vfs_close(in->fd); in->fd = -1; }

/* Is there room to unpack the packages next to what is on the disk now (the package files, if they are on it, and
 * on an update the old versions)? Blocks freed since the last commit count only after it, hence the sync. The two
 * figures go to plan, if it is not NULL. */
static int check_space(const struct pkg_header *const *h, int n, struct pkg_plan *plan)
{
    uint32_t bs = 0;
    uint64_t blocks = 0, used = 0, need = 0;
    vfs_sync();
    if (vfs_statfs(&bs, &blocks, &used) || !bs) return PKG_E_IO;
    /* the contents, a partly used last block and the records of every file, checksums and tree nodes, a reserve */
    for (int i = 0; i < n; i++) need += h[i]->total_size / bs + 3ull * h[i]->nfiles + h[i]->total_size / bs / 64 + 64;
    if (plan) { plan->need = need * bs; plan->avail = (blocks - used) * bs; }
    if (blocks - used >= need) return PKG_OK;
    if (!plan)                                              /* a question (pkg_plan) is not a refusal to log */
        kprintf("[pkg] %s needs %u MB of free disk space, %u MB are free\n", h[n - 1]->id,
                (unsigned)((need * bs + (1u << 20) - 1) >> 20), (unsigned)((blocks - used) * bs >> 20));
    return PKG_E_SPACE;
}

/* ---- one package file on its way in ---- */
struct part {
    struct inst in;
    struct pkg_meta old;                    /* the installed version, if update */
    bool update, staged;
};

static struct part *part_new(void)
{
    struct part *p = kmalloc(sizeof(*p));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->in.fd = -1;
    p->in.raw = kmalloc(IO_BUF);
    p->in.buf = kmalloc(IO_BUF);
    if (p->in.raw && p->in.buf) return p;
    kfree(p->in.raw); kfree(p->in.buf); kfree(p);
    return NULL;
}

static void part_free(struct part *p)
{
    if (!p) return;
    close_pkg(&p->in);
    kfree(p->in.raw); kfree(p->in.buf); kfree(p);
}

/* The rules about what is installed under the package's id. With writes, what an earlier operation on the id left
 * behind is finished first. */
static int check_installed(struct part *p, unsigned flags, bool writes)
{
    const char *id = p->in.meta.info.id;
    PATH_BUF(final);
    if (!final) return PKG_E_NOMEM;
    int r;
    if (writes && (r = finish_earlier(id)) != PKG_OK) return r;
    app_path(final, "", id);
    p->update = pkg_read_meta(id, &p->old) == PKG_OK;
    if (!p->update && is_dir(final)) return PKG_E_SIGNER;       /* no readable pkg.info: nobody knows whose app it is */
    if (p->update && !p->old.deps.abi != !p->in.meta.deps.abi) return PKG_E_LIBRARY;
    if (p->update && p->in.meta.info.vcode < p->old.info.vcode && !(flags & PKG_F_FORCE)) return PKG_E_DOWNGRADE;
    return PKG_OK;
}

/* Open a package file and apply the rules that need only its header and app.deps. Nothing is written but, for the
 * installer itself (writes), what an earlier operation on the id left behind. */
static int look(struct part *p, const char *path, int fd, unsigned flags, bool writes, const char *expect)
{
    int r = open_pkg(&p->in, path, fd);
    const char *id = p->in.meta.info.id;
    if (r) return r;
    if (expect && strcmp(id, expect)) return PKG_E_REPO;        /* not the app that was asked for */
    if (p->in.h.flags == PKG_HF_SYSAPP) {                       /* a newer copy of a program of the system image */
        if (p->in.repo) return PKG_E_SOURCE;                    /* never from an added repository */
        uint32_t factory, running;                              /* refused before anybody is asked for a password */
        return pkg_sysapp_versions(id, &factory, &running);
    }
    if (pkg_name_taken(id) || svc_name_reserved(id)) return PKG_E_SYSTEM;
    return check_installed(p, flags, writes);
}

struct breaks { const struct pkg_meta *lib; const char *but; bool found; };

/* Where pkg_needed_by() collects who is in the way; NULL otherwise. Under op_lock. */
static struct blockers { char (*ids)[PKG_ID_MAX]; int n, max; } *blockers;

static void check_user(const struct pkg_meta *m, const struct pkg_dep *d, void *ctx)
{
    struct breaks *b = ctx;
    if (b->but && !strcmp(m->info.id, b->but)) return;           /* it is replaced in the same operation */
    if (d->abi == b->lib->deps.abi && b->lib->info.vcode >= d->min_vcode) return;
    b->found = true;
    if (blockers && blockers->n < blockers->max) strlcpy(blockers->ids[blockers->n++], m->info.id, PKG_ID_MAX);
}

/* Would installing this library take from an installed app what it needs? but: an app that is replaced too. */
static bool breaks_user(const struct pkg_meta *lib, const char *but)
{
    struct breaks b = { lib, but, false };
    pkg_each_user(lib->info.id, check_user, &b);
    return b.found;
}

/* What the app (or library) in `app` needs beside it: *lib is the package file of a library that has to be
 * installed along, or NULL. It is looked for as <id>.c3pkg in the folder of the app's package, then in
 * PKG_SYSTEM_DIR. One library per operation. */
static int find_library(struct part *app, const char *path, unsigned flags, bool writes, struct part **lib)
{
    const struct pkg_deps *deps = &app->in.meta.deps;
    const struct pkg_dep *need = NULL;
    *lib = NULL;
    if (deps->abi) return breaks_user(&app->in.meta, NULL) ? PKG_E_NEEDED : PKG_OK;
    for (int i = 0; i < deps->n; i++) {
        if (pkg_satisfies(&deps->on[i])) continue;
        if (need) return PKG_E_DEPENDENCY;
        need = &deps->on[i];
    }
    if (!need) return PKG_OK;

    PATH_BUF(file);
    if (!file) return PKG_E_NOMEM;
    struct vstat st;
    const char *slash = NULL;
    for (const char *c = path; *c; c++) if (*c == '/') slash = c;
    size_t dir = slash ? (size_t)(slash - path) : 0;
    if (dir + 1 + strlen(need->id) + sizeof(PKG_EXT) > VPATH_MAX) return PKG_E_DEPENDENCY;
    if (slash) { memcpy(file, path, dir); file[dir] = '/'; dir++; }
    ksnprintf(file + dir, VPATH_MAX - dir, "%s%s", need->id, PKG_EXT);
    if (vfs_stat(file, &st)) {
        ksnprintf(file, VPATH_MAX, "%s/%s%s", PKG_SYSTEM_DIR, need->id, PKG_EXT);
        if (vfs_stat(file, &st)) return PKG_E_DEPENDENCY;
    }
    struct part *p = part_new();
    if (!p) return PKG_E_NOMEM;
    *lib = p;
    int r = look(p, file, -1, flags, writes, NULL);
    const struct pkg_meta *m = &p->in.meta;
    if (r) return r;
    if (strcmp(m->info.id, need->id) || m->deps.abi != need->abi || m->info.vcode < need->min_vcode) return PKG_E_DEPENDENCY;
    return breaks_user(m, app->in.meta.info.id) ? PKG_E_NEEDED : PKG_OK;
}

/* How many data packages are installed (leftovers of an interrupted install do not count) */
static int count_languages(void)
{
    struct vdirent *de = kmalloc(sizeof(*de));
    int n = 0, d = de ? vfs_opendir(PKG_LANG_DIR) : -1;
    while (d >= 0 && vfs_readdir(d, de) == 1)
        if (de->type == VT_DIR && pkg_id_language(de->name) && pkg_id_ok(de->name)) n++;
    if (d >= 0) vfs_close(d);
    kfree(de);
    return n;
}

/* Is there room for those of the parts that are new: in the table of installed apps, and in the sandbox's table
 * (libraries take no slot there)? Without the second an app would be installed and refused every permission. */
static int check_count(struct part *const *part, int n)
{
    struct pkg_info tmp;
    int have = 0, fresh = 0, apps = 0;
    for (int i = 0; i < n; i++) {
        fresh += !part[i]->update;
        apps += !part[i]->update && !part[i]->in.meta.deps.abi;
    }
    if (!fresh) return PKG_OK;
    if (part[0]->in.scan.data) return count_languages() < PKG_MAX_LANGS ? PKG_OK : PKG_E_LIMIT;  /* always alone */
    while (pkg_list(have, &tmp) == PKG_OK) have++;
    if (have + fresh > PKG_MAX_APPS) return PKG_E_LIMIT;
    return apps > sbx_app_room() ? PKG_E_APP_TABLE : PKG_OK;
}

/* Unpack a part into .staging-<id> and check all of it: contents, signature, signer, permissions, tasks. */
static int unpack(struct part *p)
{
    PATH_BUF(staging);
    if (!staging) return PKG_E_NOMEM;
    struct pkg_meta *m = &p->in.meta;
    app_path(staging, PKG_STAGING, m->info.id);
    vfs_mkdir("/data"); vfs_mkdir(root_of(m->info.id));
    if (vfs_mkdir_mode(staging, 0700)) return PKG_E_IO;
    p->staged = true;
    int r = stream(&p->in, staging);
    close_pkg(&p->in);
    if (r) return r;
    r = accept_signer(&p->in, p->update ? &p->old : NULL);
    if (r) return r;
    if (!m->deps.abi && !p->in.scan.data) {                     /* a library and data declare and start nothing */
        uint32_t request = 0;
        if ((r = check_manifest(staging, m->info.vendor, &request)) != PKG_OK) return r;
        if ((r = check_tasks(staging, m->info.id, request)) != PKG_OK) return r;
    }
    char mark[VPATH_MAX];
    struct vstat st;
    ksnprintf(mark, sizeof(mark), "%s/%s", staging, PKG_CLI_NAME);
    m->command_line = !vfs_stat(mark, &st);
    if ((r = pkg_write_meta(staging, m)) != PKG_OK) return r;
    return vfs_chmod(staging, 0755) ? PKG_E_IO : PKG_OK;
}

/* ---- the swap ---- */
struct stopped { char id[PKG_MAX_APPS][PKG_ID_MAX]; int n; };

static void collect(const struct pkg_meta *m, const struct pkg_dep *d, void *ctx)
{
    struct stopped *s = ctx;
    (void)d;
    for (int i = 0; i < s->n; i++) if (!strcmp(s->id[i], m->info.id)) return;
    if (s->n < PKG_MAX_APPS) strlcpy(s->id[s->n++], m->info.id, PKG_ID_MAX);
}

/* End every program that runs the parts or uses a library among them: their tasks first, before any file
 * changes. What was told is in s, for svc_pkg_installed(). */
static int stop_all(struct part *const *part, int n, struct stopped *s)
{
    for (int i = 0; i < n; i++) {
        const struct pkg_meta *m = &part[i]->in.meta;
        if (part[i]->in.scan.data) continue;                    /* data has nothing that runs */
        collect(m, NULL, s);
        if (m->deps.abi) pkg_each_user(m->info.id, collect, s);
    }
    for (int i = 0; i < s->n; i++) svc_pkg_stopping(s->id[i]);
    int r = PKG_OK;
    for (int i = 0; i < s->n && !r; i++) r = stop_app(s->id[i]);
    return r;
}

/* Give the staged versions their names. With two, .pair makes it one step: from the moment the file is there the
 * renames are done, now or at the next boot. */
static int commit(struct part *const *part, int n, bool *promised)
{
    if (n == 2) {
        char text[2 * PKG_ID_MAX + 2];
        int len = ksnprintf(text, sizeof(text), "%s\n%s\n", part[0]->in.meta.info.id, part[1]->in.meta.info.id);
        if (vfs_sync()) return PKG_E_IO;                        /* both staged versions are on the disk */
        int fd = vfs_open(PAIR_FILE ".tmp", VO_WRITE | VO_CREAT | VO_TRUNC);
        if (fd < 0) return PKG_E_IO;
        int r = write_full(fd, text, (uint32_t)len);
        if (vfs_close(fd) < 0 && !r) r = PKG_E_IO;
        if (!r && vfs_rename(PAIR_FILE ".tmp", PAIR_FILE)) r = PKG_E_IO;
        if (r) { vfs_remove(PAIR_FILE ".tmp"); return r; }
        *promised = true;
        if (vfs_sync()) return PKG_E_IO;
        return finish_pair(false);
    }
    const char *id = part[0]->in.meta.info.id;
    PATH_BUF(final);
    PATH_BUF(staging);
    PATH_BUF(old);
    if (!final || !staging || !old) return PKG_E_NOMEM;
    app_path(final, "", id);
    app_path(staging, PKG_STAGING, id);
    app_path(old, PKG_OLD, id);
    bool had = is_dir(final);
    if (had && vfs_rename(final, old)) return PKG_E_IO;
    if (vfs_rename(staging, final)) {
        if (had) vfs_rename(old, final);
        return PKG_E_IO;
    }
    generation++;
    return PKG_OK;
}

static int install_parts(struct part *const *part, int n)
{
    int r = PKG_OK;
    bool promised = false;
    struct stopped *s = kmalloc(sizeof(*s));
    if (!s) return PKG_E_NOMEM;
    s->n = 0;
    for (int i = 0; i < n && !r; i++) r = unpack(part[i]);
    for (int i = 0; i < n && !r; i++)                           /* signature and signer are good: whose data is there? */
        if (!part[i]->update && !part[i]->in.meta.deps.abi && !part[i]->in.scan.data) r = separate_data(&part[i]->in.meta);
    if (!r) r = stop_all(part, n, s);
    if (!r) r = commit(part, n, &promised);
    if (!r) {
        for (int i = 0; i < n; i++) {
            const struct pkg_meta *m = &part[i]->in.meta;
            if (!m->deps.abi && !part[i]->in.scan.data) pkg_installed(m->info.id);
        }
        generation++;                                           /* last: who sees the new list also finds the app in the sandbox */
        for (int i = 0; i < n; i++) {
            PATH_BUF(old);
            if (!old) break;
            app_path(old, PKG_OLD, part[i]->in.meta.info.id);
            rm_tree(old, 0);
            signer_path(old, part[i]->in.meta.info.id);        /* the installed record says it now */
            vfs_remove(old);
        }
        struct vdirent *de = kmalloc(sizeof(*de));              /* an update may have dropped a library */
        if (de) remove_orphans(de);
        kfree(de);
        if (vfs_sync()) r = PKG_E_IO;                           /* reported as installed: on the disk */
    } else if (!promised) {
        for (int i = 0; i < n; i++) {
            PATH_BUF(staging);
            if (!staging) break;
            if (!part[i]->staged) continue;
            app_path(staging, PKG_STAGING, part[i]->in.meta.info.id);
            rm_tree(staging, 0);
        }
        vfs_sync();                                             /* what it took is free again */
    }                                                           /* else the renames are finished later */
    for (int i = 0; i < s->n; i++) svc_pkg_installed(s->id[i]);  /* the tasks of whatever version is there now */
    kfree(s);
    return r;
}

/* ---- a system app update ---- */
static void system_staging(char *out, const char *id)
{
    ksnprintf(out, VPATH_MAX, "%s/%s%s", SYSTEM_DIR, SYSAPP_STAGING_NAME, id);
}

/* The signature of a system app update has to be the vendor's. 0 with the key noted in the record, or PKG_E_*. */
static int accept_vendor(struct inst *in)
{
    pkg_key_fingerprint(in->signer, in->meta.info.key);
    in->meta.info.vendor = in->vendor_key;
    return in->vendor_key ? PKG_OK : PKG_E_SIGNER;
}

/* Unpack, check and hand over, with root's rights: the caller has decided that this package may be installed.
 * approved: the target an administrator approved, which the app.sys unpacked here has to have, or NULL. */
static int hand_over(struct inst *in, const char *approved)
{
    PATH_BUF(staging);
    if (!staging) return PKG_E_NOMEM;
    const char *id = in->meta.info.id;
    system_staging(staging, id);
    vfs_mkdir("/data"); vfs_mkdir(SYSTEM_DIR);
    rm_tree(staging, 0);
    if (vfs_mkdir_mode(staging, 0700)) return PKG_E_IO;
    int r = stream(in, staging);
    close_pkg(in);
    if (!r) r = accept_vendor(in);
    uint8_t d[32] = { 0 };                      /* set below whenever it is passed on */
    if (!r && approved) {
        char target[PKG_TARGET_LEN];
        sha256_final(&in->record, d);
        pkg_digest_target(d, target);
        const char *name = pkg_system_app_name(id);             /* never the name the package gives */
        pkg_target_words(target, in->record_version, name ? name : id);
        if (strcmp(target, approved)) r = PKG_E_PERM;           /* not the record, version and name approved */
    }
    if (!r && (vfs_chmod(staging, 0755) || vfs_sync())) r = PKG_E_IO;
    /* The loader checks the digest again on the files it takes, and renames staging away when it succeeds. */
    if (!r) r = sysapp_install(id, staging, approved ? d : NULL);
    if (r) rm_tree(staging, 0);
    else generation++;
    if (vfs_sync() && !r) r = PKG_E_IO;
    return r;
}

/* The rest of an installation whose package is a system app update. A program needs an administrator's approval for
 * exactly this app.sys ("update-install"), root or not; the console and a service need to be root. A program that
 * runs keeps the copy it was started from. */
static int install_system(struct part *p, unsigned flags, struct pkg_info *out, struct pkg_plan *plan,
                          const struct pkg_consent *consent)
{
    const struct pkg_header *h[1] = { &p->in.h };
    int r = check_space(h, 1, plan);
    if (r || plan) return r;
    bool program = consent && consent->program;
    bool allowed = program ? consent->given : !current_task->uid;
    if ((flags & PKG_F_VERIFY_ONLY) || !allowed) {             /* the checks only: nothing is written */
        r = stream(&p->in, NULL);
        if (!r) r = accept_vendor(&p->in);
        if (out) *out = p->in.meta.info;
        return r || (flags & PKG_F_VERIFY_ONLY) ? r : PKG_E_PERM;
    }
    uint16_t was = current_task->uid;
    current_task->uid = 0;                      /* the approval is the whole right to install this one update */
    r = hand_over(&p->in, program ? consent->target : NULL);
    current_task->uid = was;
    if (out) *out = p->in.meta.info;
    return r;
}

/* What is installed with app: the library it needs, if any, and room for both. part[0..n-1] is the list in the order
 * they get their names; *lib is the library's part or NULL, freed by the caller also on an error. */
static int plan_parts(struct part *app, const char *path, unsigned flags, bool writes, struct pkg_progress *progress,
                      struct pkg_plan *plan, struct part **lib, struct part *part[2], int *n)
{
    int r = find_library(app, path, flags, writes, lib);
    if (r) return r;
    if (*lib) {
        (*lib)->in.progress = progress;
        (*lib)->in.meta.automatic = (*lib)->update ? (*lib)->old.automatic : true;
        if (progress) progress->total += (*lib)->in.h.total_size;
        if (plan) plan->lib = (*lib)->in.meta.info;
        part[(*n)++] = *lib;                                    /* the library gets its name first */
    }
    app->in.meta.automatic = app->update && app->old.automatic;
    part[(*n)++] = app;
    if ((r = check_count(part, *n)) != PKG_OK) return r;
    const struct pkg_header *h[2] = { &part[0]->in.h, *n == 2 ? &part[1]->in.h : NULL };
    return check_space(h, *n, plan);
}

/* An installation from an added repository. */
struct from_repo {
    const char *id, *app;               /* the repository, and the app that has to be in the file */
    int fd;                             /* the package file, opened with the caller's own rights */
    bool approve;                       /* the caller is not root: an administrator's consent is needed */
};

static int install_locked(const char *path, unsigned flags, struct pkg_info *out, uint8_t *icon,
                          struct pkg_progress *progress, struct pkg_plan *plan, const struct from_repo *from,
                          const struct pkg_consent *consent)
{
    struct part *app = part_new(), *lib = NULL, *part[2];
    const char *repo = from ? from->id : NULL;
    /* a package file that was approved: pkg_install_run() opened it and lends root's rights */
    bool file = consent && consent->file && consent->given;
    int r = PKG_E_NOMEM, n = 0, fd = from ? from->fd : file ? consent->fd : -1;
    if (!app) {
        if (fd >= 0) vfs_close(fd);
        return r;
    }
    if (file) app->in.approved = consent->digest;
    app->in.icon = icon;
    app->in.progress = progress;
    app->in.repo = repo;                                        /* a library that comes along never has one */
    if (repo) flags &= ~(unsigned)PKG_F_FORCE;
    bool writes = !plan && !(flags & PKG_F_VERIFY_ONLY) && !current_task->uid;     /* everyone else gets the checks only */
    if (from && from->approve) writes = false;                  /* nothing before the administrator has agreed */

    /* 1. the headers; then the rules that need no contents. Nothing is written. */
    r = look(app, path, fd, flags, writes, from ? from->app : NULL);
    if (!r && repo && app->in.meta.deps.abi) r = PKG_E_LIBRARY;
    if (!r && repo && app->in.h.flags == PKG_HF_DATA) r = PKG_E_REPO;      /* repositories serve apps */
    struct pkg_info *info = &app->in.meta.info;
    if (info->id[0]) {
        if (progress) { progress->total = app->in.h.total_size; progress->info = *info; }
        if (out) *out = *info;
        if (plan) plan->app = *info;
    }
    if (!r && app->in.h.flags == PKG_HF_SYSAPP) {
        r = install_system(app, flags, out, plan, consent);
        goto done;
    }
    if (!r) r = plan_parts(app, path, flags, writes, progress, plan, &lib, part, &n);
    if (r || plan) goto done;
    if (file && strcmp(consent->library, lib ? lib->in.meta.info.id : "")) { r = PKG_E_PERM; goto done; }
    /* asked here, so that the approval is for what is about to be installed: this version and this library */
    if (from && from->approve) {
        char approved[PKG_ID_MAX] = "";
        if (lib) strlcpy(approved, lib->in.meta.info.id, sizeof(approved));
        /* the window shows the name: one that reads as the system's is refused before anybody sees it */
        r = pkg_looks_like_system(info->id, info->name) ? PKG_E_LOOKALIKE
            : pkg_repo_approved(from->id, from->app, info->vcode, approved, info->name);
        if (r) goto done;
        writes = true;                  /* now what was skipped: earlier work on the id, and the rules again */
        if ((r = check_installed(app, flags, true)) != PKG_OK) goto done;
        /* finishing it may have changed what is installed: what comes along is looked for again */
        part_free(lib);
        lib = NULL;
        n = 0;
        if (progress) progress->total = app->in.h.total_size;
        r = plan_parts(app, path, flags, true, progress, NULL, &lib, part, &n);
        if (!r && strcmp(approved, lib ? lib->in.meta.info.id : "")) r = PKG_E_PERM;    /* not what was approved */
        if (r) goto done;
    }

    /* Only root writes. Everyone else (and "verify") gets the full check of the package's contents and signature,
     * and stops; a library that would come along was checked by its header only. */
    if (!writes) {
        r = stream(&app->in, NULL);
        if (!r) {
            r = accept_signer(&app->in, app->update ? &app->old : NULL);
            if (out) *out = *info;
            if (!r && !(flags & PKG_F_VERIFY_ONLY)) r = PKG_E_PERM;
        }
        goto done;
    }

    /* 2. unpack next to the final places while hashing; the signatures decide at the end. Until then the files
     *    are in hidden directories only root can enter, which the loader never looks at. 3. swap. */
    r = install_parts(part, n);
    if (out) *out = *info;
done:
    part_free(lib);
    part_free(app);
    return r;
}

void pkg_hold(void) { rmutex_lock(&op_lock); }
void pkg_release(void) { rmutex_unlock(&op_lock); }

int pkg_install_run(const char *path, unsigned flags, struct pkg_info *out, uint8_t *icon,
                    struct pkg_progress *progress, const struct pkg_consent *consent)
{
    if (!ready) return PKG_E_IO;
    struct pkg_consent c = consent ? *consent : (struct pkg_consent){ 0 };
    uint16_t was = current_task->uid;
    bool approved = c.file && c.given && was && !(flags & PKG_F_VERIFY_ONLY);
    if (approved) {
        /* opened with the caller's own rights: what is read below as root is this file and no other */
        c.fd = vfs_open(path, VO_READ);
        if (c.fd < 0) return PKG_E_IO;
        flags &= ~(unsigned)PKG_F_FORCE;                /* the question said nothing about an older version */
    } else {
        c.file = false;
    }
    rmutex_lock(&op_lock);
    if (approved) current_task->uid = 0;                /* the approval is the right to install this one file */
    int r = install_locked(path, flags, out, icon, progress, NULL, NULL, consent ? &c : NULL);
    current_task->uid = was;
    rmutex_unlock(&op_lock);
    return r;
}

int pkg_install_repo(const char *path, const char *id, const char *app, struct pkg_info *out)
{
    uint8_t signer[PKG_REPO_SIGNERS][32];
    if (!ready) return PKG_E_IO;
    if (pkg_repo_signers(id, signer) <= 0) return PKG_E_NOTFOUND;
    /* opened once, with the caller's own rights: what is read below as root is this file and no other */
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return PKG_E_IO;
    uint16_t was = current_task->uid;
    struct from_repo from = { id, app, fd, was != 0 };
    rmutex_lock(&op_lock);
    current_task->uid = 0;              /* install_locked() writes nothing for a caller without the approval */
    int r = install_locked(path, 0, out, NULL, NULL, NULL, &from, NULL);
    current_task->uid = was;
    rmutex_unlock(&op_lock);
    return r;
}

int pkg_source(const char *app_id, char repo[PKG_REPO_ID_MAX])
{
    struct pkg_meta m;
    if (!ready || !pkg_id_ok(app_id) || pkg_read_meta(app_id, &m) || !m.repo[0]) return PKG_E_NOTFOUND;
    strlcpy(repo, m.repo, PKG_REPO_ID_MAX);
    return PKG_OK;
}

int pkg_plan(const char *path, struct pkg_plan *out)
{
    memset(out, 0, sizeof(*out));
    if (!ready) return PKG_E_IO;
    rmutex_lock(&op_lock);
    int r = install_locked(path, PKG_F_VERIFY_ONLY, NULL, NULL, NULL, out, NULL, NULL);
    rmutex_unlock(&op_lock);
    return r;
}

int pkg_needed_by(const char *path, char ids[][PKG_ID_MAX], int max)
{
    struct pkg_plan plan;
    struct blockers found = { ids, 0, max };
    if (!ready) return 0;
    memset(&plan, 0, sizeof(plan));
    rmutex_lock(&op_lock);
    blockers = &found;
    int r = install_locked(path, PKG_F_VERIFY_ONLY | PKG_F_FORCE, NULL, NULL, NULL, &plan, NULL, NULL);
    blockers = NULL;
    rmutex_unlock(&op_lock);
    return r == PKG_E_NEEDED ? found.n : 0;
}

int pkg_install(const char *path, unsigned flags, struct pkg_info *out, uint8_t *icon)
{
    struct pkg_consent consent = { .program = pkg_asked_by_program() };
    if (!(flags & PKG_F_VERIFY_ONLY)) pkg_take_consent(path, &consent);
    return pkg_install_run(path, flags, out, icon, NULL, &consent);
}

int pkg_system_revert(const char *id)
{
    if (!ready) return PKG_E_IO;
    if (!pkg_id_ok(id)) return PKG_E_ID;
    uint32_t factory, running;
    int r = pkg_sysapp_versions(id, &factory, &running);
    if (r) return r;
    if (pkg_asked_by_program()) {
        char target[PKG_TARGET_LEN];
        pkg_revert_target(id, target);
        if (session_admin_use(SESSION_ADMIN_UPDATE_INSTALL, target) != 1) return PKG_E_PERM;
    } else if (current_task->uid) {
        return PKG_E_PERM;
    }
    uint16_t was = current_task->uid;
    rmutex_lock(&op_lock);
    current_task->uid = 0;
    r = sysapp_revert(id);                  /* no removal hook: the app's data and permissions stay */
    if (!r) {
        generation++;
        if (vfs_sync()) r = PKG_E_IO;
    }
    current_task->uid = was;
    rmutex_unlock(&op_lock);
    return r;
}

static int remove_as_root(const char *id, unsigned flags)
{
    PATH_BUF(final);
    PATH_BUF(trash);
    if (!final || !trash) return PKG_E_NOMEM;
    if (!ready) return PKG_E_IO;
    if (!pkg_id_ok(id)) return PKG_E_ID;
    /* The files of a package that lost its name to a program of the system may go. The running program of that name,
     * its permissions and its data folder are the system's. */
    bool system = sysimg_find(id) != NULL, data = pkg_id_language(id);
    if (system && (flags & PKG_F_PURGE)) return PKG_E_SYSTEM;
    rmutex_lock(&op_lock);
    app_path(final, "", id);
    app_path(trash, PKG_TRASH, id);
    int r = finish_earlier(id);
    bool stopped = false;
    if (!r && !system && !data && is_dir(final)) {             /* a library in use stays, forced or not */
        int users = 0;
        struct pkg_meta m;
        if (!pkg_read_meta(id, &m) && m.deps.abi) pkg_each_user(id, count_user, &users);
        if (users) r = PKG_E_NEEDED;
        if (!r) { svc_pkg_stopping(id); stopped = true; }
    }
    if (!r) r = !is_dir(final) ? PKG_E_NOTFOUND : system || data ? PKG_OK : stop_app(id);
    /* the data goes first: if that is interrupted, the app is still there and the removal can be repeated */
    if (!r && (flags & PKG_F_PURGE) && !data && sbx_appdata_purge(id)) r = PKG_E_IO;
    /* out of sight in one atomic step; from here on the removal is always finished, now or later */
    if (!r && vfs_rename(final, trash)) r = PKG_E_IO;
    if (!r) {
        if (finish_removal(id)) r = PKG_E_IO;
        generation++;
        struct vdirent *de = kmalloc(sizeof(*de));              /* a library that only this app needed goes with it */
        if (de && !r) remove_orphans(de);
        kfree(de);
        if (vfs_sync()) r = PKG_E_IO;                           /* reported as removed: on the disk */
    }
    if (stopped && is_dir(final)) svc_pkg_installed(id);        /* it is still there: its tasks go on */
    rmutex_unlock(&op_lock);
    return r;
}

/* Root removes; a program of another user needs an administrator's approval of exactly this app, as it is now
 * ("pkg-remove", pkg_remove_target()). Looked at and removed under one lock. */
int pkg_remove(const char *id, unsigned flags)
{
    if (!current_task->uid) return remove_as_root(id, flags);
    if (!ready || !pkg_id_ok(id) || !pkg_asked_by_program()) return PKG_E_PERM;
    char target[PKG_FILE_TARGET_LEN];
    int r = PKG_E_PERM;
    rmutex_lock(&op_lock);
    if (pkg_local_remove_target(id, flags, target) && session_admin_use("pkg-remove", target) == 1) {
        uint16_t was = current_task->uid;
        current_task->uid = 0;          /* the approval is the right to remove this one app */
        r = remove_as_root(id, flags);
        current_task->uid = was;
    }
    rmutex_unlock(&op_lock);
    return r;
}
