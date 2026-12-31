/* Driver modules: drivers in signed files of their own, loaded when the system starts (docs/driver-modules.md).
 *
 * The system image has one of each. Root can install another on the data partition ("module install"), and the next
 * start uses that one, so a driver changes without a new kernel. The way back needs nobody: an installed module that
 * is refused, or whose driver does not start, is replaced by the image's in the same boot. A driver starts in a task
 * of its own, so one that faults or hangs there costs its device and not the start of the system; the next start
 * then uses the image's (not this one: the device may still write to the memory of the faulty driver). One that
 * brings the system down is given up after MAX_TRIES starts that did not last: they are counted in a file before it
 * is loaded, and the count goes once the system has run for SETTLE_MS.
 *
 * Only what the machine has a device for is loaded (kernel/driver_match.c). An installed module may also have a name
 * that the image does not know: it is chosen in the same way, and without it there is just no driver.
 *
 * The code goes into an arena inside the kernel image, so that it is within reach of the kernel's functions
 * (-mcmodel=kernel) and virt_to_phys() works for its data. The arena is never writable and executable at the same
 * time: a module is put together while its pages are data, then its code becomes read-only and executable and its
 * constants read-only. A module is never unloaded: interrupt handlers and tables keep pointers into it. The memory
 * of a driver that did not start stays taken for the same reason. */
#include "kernel.h"
#include "ksync.h"
#include "c3os.h"
#include "shell.h"
#include "vfs.h"
#include "driver.h"
#include "kmod.h"
#include "display.h"
#include "gpu.h"
#include "igd_audio.h"
#include "igd_guard.h"
#include "pkg.h"
#include "pkg_internal.h"        /* pkg_key_hex() */
#include "session.h"
#include "sha256.h"
#include "arch.h"

#define ARENA_SIZE  (1u << 20)
#define MODULES_MAX 16                      /* loaded, and drivers of the system image */
#define ADDED_MAX   8                       /* installed ones that the image has no driver of the name for */
#define LINKED_MAX  32
#define CHANGES_MAX 24                      /* names installed or removed since the start */
#define DIR_PARENT  "/data/system"
#define DIR         DIR_PARENT "/drivers"   /* <name>.kmod; .tries: one digit; .repo: see repo_of(); .version, .<repository>: see highest() */
#define PATH_LEN    (sizeof(DIR) + KMOD_NAME_MAX + PKG_REPO_ID_MAX + 8)
#define MAX_TRIES   2
#define SETTLE_MS   30000
#define START_MS    15000                   /* for the start function of a driver */

static uint8_t arena[ARENA_SIZE] __attribute__((section(".noinit"), aligned(KMOD_PAGE)));
static uint32_t arena_used;             /* whole pages */
/* Written by modules_init() in the init task, then by whoever holds start_lock */
static struct module {
    const struct driver *driver;
    uint32_t size;
    uint64_t text, text_size;           /* its code */
    uint8_t of;                         /* its index in known[] */
    bool installed;                     /* from the data partition */
    bool tried, started;
    bool failed;                        /* it faulted, at any time, or its start function did not return */
    bool worked, refused;               /* driver_result(): it took a device; it could not use one */
    bool settled;                       /* its file has been dealt with: given up, or no longer the one that runs */
    bool replaced;                      /* it did not start: the image's one took its place */
} loaded[MODULES_MAX];
static int nloaded;
/* Every driver there is a file of, first those of the image. Only modules_init() changes it, but for passed_over. */
static struct known {
    const char *name;
    int image;                          /* index in module_shipped, -1: only installed */
    uint8_t *file;                      /* the installed module, checked, while modules_init() runs; NULL: not used */
    size_t len;
    struct driver_device *devices;      /* the list of the installed one, kept for /proc/hardware */
    uint32_t ndevices;
    bool present;                       /* there was an installed module when the system started */
    uint32_t version;                   /* of it, 0: not known */
    struct kmod_keys keys;              /* of the added repository it came from */
    bool counted;                       /* this start is in its count */
    bool image_fits;                    /* the image's may take over if the installed one does not start */
    const char *passed_over;            /* why the installed one is not used */
    const char *left_out;               /* why nothing is loaded ... */
    const char *rival;                  /* ... or the driver that has its device */
} known[MODULES_MAX + ADDED_MAX];
static int nknown;
static char added[ADDED_MAX][KMOD_NAME_MAX];
static bool busy;                       /* one install or remove at a time */
static sem_t trouble;                   /* for settle_task(): look at `failed` and `refused` */

static void path_of(char *out, const char *name, const char *ext) { ksnprintf(out, PATH_LEN, "%s/%s.%s", DIR, name, ext); }

static int image_index(const char *name)
{
    for (int i = 0; i < MODULES_MAX && module_shipped[i].name; i++) if (!strcmp(module_shipped[i].name, name)) return i;
    return -1;
}

static bool linked(const char *name)
{
    for (const struct driver *const *d = __start_drivers; d < __stop_drivers; d++)
        if (!strcmp((*d)->name, name)) return true;
    return false;
}

static bool name_taken(const char *name)
{
    if (linked(name)) return true;
    for (int i = 0; i < nloaded; i++) if (!loaded[i].replaced && !strcmp(loaded[i].driver->name, name)) return true;
    return false;
}

static const char *read_file(const char *path, uint8_t **file, size_t *len)
{
    struct vstat st;
    if (vfs_stat(path, &st) || st.type != VT_FILE) return "no such file";
    if (st.size < sizeof(struct kmod_header) + KMOD_SIG_LEN || st.size > KMOD_MAX_FILE) return "not a driver module";
    uint8_t *buf = kmalloc_owner(st.size, OWNER_KERNEL);
    if (!buf) return "no memory";
    int fd = vfs_open(path, VO_READ);
    size_t got = 0;
    for (int n; fd >= 0 && got < st.size && (n = vfs_read(fd, buf + got, (uint32_t)(st.size - got))) > 0; ) got += (size_t)n;
    if (fd >= 0) vfs_close(fd);
    if (got != st.size) { kfree(buf); return "cannot read the file"; }
    *file = buf;
    *len = got;
    return NULL;
}

/* The driver's own description, now with its final addresses: everything in it has to lie inside the module */
static const struct driver *find_driver(const struct kmod *m, uint64_t va)
{
    const struct kmod_header *h = &m->h;
    if (h->driver % _Alignof(struct driver) || h->driver < m->rodata_at || h->rodata < sizeof(struct driver) ||
        h->driver - m->rodata_at > h->rodata - sizeof(struct driver)) return NULL;
    const struct driver *d = (const struct driver *)(uintptr_t)(va + h->driver);
    uint64_t name = (uint64_t)(uintptr_t)d->name, start = (uint64_t)(uintptr_t)d->start;
    size_t n = strlen(h->name) + 1;
    if (name < va + m->rodata_at || name > va + m->rodata_at + h->rodata || va + m->rodata_at + h->rodata - name < n ||
        memcmp(d->name, h->name, n)) return NULL;
    return start >= va && start < va + h->text ? d : NULL;
}

/* All of it or nothing: a new file takes the place of the old one when it is on the disk */
static bool save_file(const char *path, const void *data, size_t len)
{
    char tmp[PATH_LEN + 4];
    ksnprintf(tmp, sizeof(tmp), "%s.new", path);
    (void)vfs_mkdir("/data");           /* a fresh disk has none */
    (void)vfs_mkdir(DIR_PARENT);
    (void)vfs_mkdir_mode(DIR, 0700);
    int fd = vfs_create(tmp, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    for (int n; done < len && (n = vfs_write(fd, (const uint8_t *)data + done, (uint32_t)(len - done))) > 0; ) done += (size_t)n;
    bool ok = done == len && !vfs_fsync(fd);
    ok = !vfs_close(fd) && ok;
    if (ok && !vfs_rename(tmp, path)) return !vfs_sync();
    (void)vfs_remove(tmp);
    return false;
}

/* Starts with the installed module that have not lasted */
static int tries(const char *name)
{
    char path[PATH_LEN], c = '0';
    path_of(path, name, "tries");
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return 0;
    int n = vfs_read(fd, &c, 1);
    vfs_close(fd);
    return n == 1 && c >= '0' && c <= '9' ? c - '0' : MAX_TRIES;    /* a damaged count: do not run it */
}

static void forget_tries(const char *name)
{
    char path[PATH_LEN];
    path_of(path, name, "tries");
    if (!vfs_remove(path)) (void)vfs_sync();
}

/* The added repository an installed module came from: its id, "" for the vendor's */
static void repo_of(const char *name, char id[PKG_REPO_ID_MAX])
{
    char path[PATH_LEN];
    path_of(path, name, "repo");
    int fd = vfs_open(path, VO_READ), n = fd < 0 ? 0 : vfs_read(fd, id, PKG_REPO_ID_MAX - 1);
    if (fd >= 0) vfs_close(fd);
    id[n > 0 ? n : 0] = 0;
}

/* Its signers as they are now: none once the repository was removed, so its drivers stop with it */
static bool repo_keys(const char *id, struct kmod_keys *keys)
{
    _Static_assert(KMOD_KEYS_MAX == PKG_REPO_SIGNERS, "all signers of a repository");
    int n = pkg_repo_signers(id, keys->key);
    keys->n = n > 0 ? n : 0;
    return n > 0;
}

/* The highest version of this driver that was ever installed here from this source, 0: none. It outlives the module,
 * so that removing a module and installing an older one is no way back to its mistakes. Each repository has its own
 * count: none can block the vendor's driver with a high number. */
static uint32_t highest(const char *name, const char *repo)
{
    char path[PATH_LEN], text[12] = "";
    path_of(path, name, repo[0] ? repo : "version");
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return 0;
    int n = vfs_read(fd, text, sizeof(text) - 1);
    vfs_close(fd);
    uint64_t v = 0;
    int i = 0;
    for (; i < n && text[i] >= '0' && text[i] <= '9'; i++) v = v * 10 + (uint64_t)(text[i] - '0');
    if (n > 0 && i == n && v && v <= 0xffffffffu) return (uint32_t)v;
    kprintf("[module] %s: the record of its highest version is damaged and does not count\n", name);
    return 0;
}

static bool save_highest(const char *name, const char *repo, uint32_t version)
{
    char path[PATH_LEN], text[12];
    if (version <= highest(name, repo)) return true;
    path_of(path, name, repo[0] ? repo : "version");
    return save_file(path, text, (size_t)ksnprintf(text, sizeof(text), "%u", (unsigned)version));
}

/* The next start uses the image's module instead of this one, or none */
static void give_up(struct module *m)
{
    char count[PATH_LEN], digit = '0' + MAX_TRIES;
    if (!m->installed || __atomic_exchange_n(&m->settled, true, __ATOMIC_ACQ_REL)) return;
    path_of(count, m->driver->name, "tries");
    if (save_file(count, &digit, 1)) kprintf("[module] %s: the next start %s\n", m->driver->name,
                                            known[m->of].image < 0 ? "is without it" : "uses the one of the system image");
}

static const char no_room[] = "no room for another module";

static uint32_t image_version(int image)
{
    struct kmod_header h;
    memcpy(&h, module_shipped[image].start, sizeof(h));
    return h.version;
}

/* repo: "" for a module with the vendor's signature */
static const char *version_ok(const struct kmod_header *h, int image, const char *repo)
{
    if (image >= 0 && repo[0]) return "a driver of the system has this name";
    if (image >= 0 && h->version <= image_version(image)) return "it is not newer than the one of the system image";
    return h->version < highest(h->name, repo) ? "a newer version of it was installed before" : NULL;
}

/* `file` does not change meanwhile: what is checked is what is loaded. NULL and a new last entry in `loaded`, or
 * why not. With `try` it is only put together, where the next one goes too: everything is known but the room. */
static const char *load(const uint8_t *file, size_t len, int of, bool installed, bool try)
{
    struct kmod m;
    const char *why = kmod_open(file, len, kmod_interface, installed ? &known[of].keys : NULL, &m);
    if (why) return why;
    if (strcmp(m.h.name, known[of].name)) return "it is the module of another driver";
    if (name_taken(m.h.name)) return "a driver of this name is already in the kernel";
    if (nloaded == MODULES_MAX || m.size > ARENA_SIZE - arena_used) return no_room;

    uint8_t *dest = arena + arena_used;
    uint64_t va = (uint64_t)(uintptr_t)dest;
    if ((why = kmod_load(&m, dest, va, module_symbol))) return why;    /* still plain data: the next one may use it */
    const struct driver *d = find_driver(&m, va);
    if (!d) return "it does not describe its driver";
    if (try) return NULL;
    x86_image_protect(va, m.rodata_at / KMOD_PAGE, false, true);
    x86_image_protect(va + m.rodata_at, (m.data_at - m.rodata_at) / KMOD_PAGE, false, false);
    arena_used += m.size;
    loaded[nloaded++] = (struct module){ .driver = d, .size = m.size, .text = va, .text_size = m.h.text,
                                          .of = (uint8_t)of, .installed = installed };
    return NULL;
}

static bool load_from_image(int of)
{
    const struct module_shipped *s = &module_shipped[known[of].image];
    const char *why = load(s->start, (size_t)(s->end - s->start), of, false, false);
    if (why) { known[of].left_out = why; kprintf("[module] %s of the system image: %s\n", s->name, why); }
    return !why;
}

/* ---- choosing, before the first one is loaded ---- */

static void pass_over(struct known *k, const char *why)
{
    kfree(k->file);
    k->file = NULL;
    k->passed_over = why;
    if (k->counted) forget_tries(k->name);
    k->counted = false;
    kprintf("[module] %s: the installed module is not used: %s\n", k->name, why);
}

/* The installed module of this name, if there is one and it is good */
static void look_at(int of)
{
    struct known *k = &known[of];
    char path[PATH_LEN];
    struct vstat st;
    struct kmod m;
    path_of(path, k->name, "kmod");
    if (vfs_stat(path, &st)) return;
    k->present = true;
    char repo[PKG_REPO_ID_MAX];
    repo_of(k->name, repo);
    const char *why = repo[0] && !repo_keys(repo, &k->keys) ? "its repository was removed" : NULL;
    if (!why) why = read_file(path, &k->file, &k->len);
    if (!why) why = kmod_open(k->file, k->len, kmod_interface, repo[0] ? &k->keys : NULL, &m);
    if (!why) k->version = m.h.version;
    if (!why && (k->devices = kmalloc_owner(m.h.ndevices * sizeof(*k->devices), OWNER_KERNEL))) {
        memcpy(k->devices, m.devices, m.h.ndevices * sizeof(*k->devices));
        k->ndevices = m.h.ndevices;
    }
    if (!why) why = load(k->file, k->len, of, true, true);
    if (!why) why = version_ok(&m.h, k->image, m.vendor ? "" : repo);
    if (!why && tries(k->name) >= MAX_TRIES)
        why = "its driver faulted or could not use its device, or the system did not stay up with it";
    if (why) pass_over(k, why);
}

/* Installed modules with a name of their own, in the order of their names */
static void look_for_added(void)
{
    struct vdirent e;
    int fd = vfs_opendir(DIR), n = 0;
    while (fd >= 0 && vfs_readdir(fd, &e) == 1) {
        size_t len = strlen(e.name);
        if (e.type != VT_FILE || len < 6 || strcmp(e.name + len - 5, ".kmod")) continue;
        e.name[len - 5] = 0;
        if (!kmod_name_ok(e.name) || image_index(e.name) >= 0) continue;
        int at = n;
        while (at && strcmp(added[at - 1], e.name) > 0) at--;
        if (n == ADDED_MAX) {
            kprintf("[module] %s: left out, %d additional modules are the limit\n", at == n ? e.name : added[n - 1], ADDED_MAX);
            if (at == n) continue;
            n--;
        }
        memmove(added[at + 1], added[at], (size_t)(n - at) * KMOD_NAME_MAX);
        strlcpy(added[at], e.name, KMOD_NAME_MAX);
        n++;
    }
    if (fd >= 0) vfs_close(fd);
    for (int i = 0; i < n; i++) known[nknown++] = (struct known){ .name = added[i], .image = -1 };
}

/* The file that would be loaded for it now */
static const uint8_t *file_of(const struct known *k, bool image, size_t *len)
{
    *len = k->len;
    if (k->file && !image) return k->file;
    if (k->image < 0) return NULL;
    *len = (size_t)(module_shipped[k->image].end - module_shipped[k->image].start);
    return module_shipped[k->image].start;
}

static struct driver_device have[HARDWARE_MAX];
static unsigned nhave;
static struct driver_candidate cand[LINKED_MAX + MODULES_MAX + ADDED_MAX];
static uint32_t cand_size[MODULES_MAX + ADDED_MAX];

/* Fills cand[]: the drivers linked in, then one for each of known[]. `image`: this one with the image's list. */
static struct driver_candidate *choose(int image)
{
    unsigned n = 0;
    for (const struct driver *const *d = __start_drivers; d < __stop_drivers && n < LINKED_MAX; d++)
        cand[n++] = (struct driver_candidate){ .name = (*d)->name, .devices = (const uint8_t *)(*d)->devices,
                                               .ndevices = (*d)->ndevices, .order = (*d)->order, .in_kernel = true };
    struct driver_candidate *first = &cand[n];
    for (int i = 0; i < nknown; i++) {
        struct kmod m;
        size_t len;
        const uint8_t *file = file_of(&known[i], i == image, &len);
        cand[n] = (struct driver_candidate){ .name = known[i].name, .additional = known[i].image < 0 };
        cand_size[i] = 0;
        if (file && !kmod_open(file, len, kmod_interface, &known[i].keys, &m)) {
            cand[n].devices = m.devices;
            cand[n].ndevices = m.h.ndevices;
            cand[n].order = m.order;
            cand_size[i] = m.size;
        }
        n++;
    }
    drivers_choose(cand, n, have, nhave);
    return first;
}

/* One round of the choice. An installed module that turns out to be of no use is dropped: then another round. */
static bool settled_choice(void)
{
    const struct driver_candidate *c = choose(-1);
    uint32_t size = 0;
    int largest = -1, count = 0;
    for (int i = 0; i < nknown; i++) {
        if (!c[i].fits && known[i].file && known[i].image >= 0) {
            pass_over(&known[i], "this machine has no device for it");
            return false;
        }
        if (!c[i].fits || c[i].rival) continue;
        size += cand_size[i];
        count++;
        if (known[i].file && (largest < 0 || cand_size[i] > cand_size[largest])) largest = i;
    }
    if ((size > ARENA_SIZE || count > MODULES_MAX) && largest >= 0) { pass_over(&known[largest], no_room); return false; }
    for (int i = 0; i < nknown; i++) {
        struct known *k = &known[i];
        if (!k->file || k->counted || !c[i].fits || c[i].rival) continue;
        char count_file[PATH_LEN], digit = (char)('0' + tries(k->name) + 1);
        path_of(count_file, k->name, "tries");
        if (!save_file(count_file, &digit, 1)) { pass_over(k, "its start cannot be recorded on the disk"); return false; }
        k->counted = true;
    }
    return true;
}

void modules_init(void)
{
    static bool fits[MODULES_MAX + ADDED_MAX];
    sem_init(&trouble, 0);
    nhave = hardware_devices(have, HARDWARE_MAX);
    for (int i = 0; i < MODULES_MAX && module_shipped[i].name; i++)
        known[nknown++] = (struct known){ .name = module_shipped[i].name, .image = i };
    look_for_added();
    for (int i = 0; i < nknown; i++) look_at(i);
    while (!settled_choice()) { }       /* each round drops one */

    for (int i = 0; i < nknown; i++) {
        if (!known[i].file || known[i].image < 0) continue;
        const struct driver_candidate *c = choose(i);
        known[i].image_fits = c[i].fits && !c[i].rival;
    }
    const struct driver_candidate *c = choose(-1);
    for (int i = 0; i < nknown; i++) {
        struct known *k = &known[i];
        fits[i] = c[i].fits && !c[i].rival;
        if (fits[i]) continue;
        k->rival = c[i].rival;
        k->left_out = c[i].rival ? "another driver has its device" : !c[i].ndevices ? "there is no usable module of it"
                                 : "this machine has no device for it";
        kprintf("[module] %s: not loaded: %s%s%s\n", k->name, k->left_out, k->rival ? ": " : "", k->rival ? k->rival : "");
        if (k->counted) forget_tries(k->name);
    }
    for (int i = 0; i < nknown; i++) {
        struct known *k = &known[i];
        if (!fits[i]) continue;
        if (k->file) {
            const char *why = load(k->file, k->len, i, true, false);
            if (!why) continue;
            pass_over(k, why);
            if (!k->image_fits) { k->left_out = why; continue; }
        }
        (void)load_from_image(i);
    }
    for (int i = 0; i < nknown; i++) { kfree(known[i].file); known[i].file = NULL; }
}

const char *modules_driver_of(const struct driver_device *d, const char **state)
{
    for (int i = 0; i < nloaded; i++) {
        const struct module *m = &loaded[i];
        if (m->replaced) continue;
        for (uint32_t k = 0; k < m->driver->ndevices; k++) {
            if (!device_matches(&m->driver->devices[k], d)) continue;
            *state = m->failed || (m->tried && !m->started) ? "failed" : m->started ? "started" : "loaded";
            return m->driver->name;
        }
    }
    for (int i = 0; i < nknown; i++) {
        if (!known[i].left_out) continue;
        for (uint32_t k = 0; k < known[i].ndevices; k++)
            if (device_matches(&known[i].devices[k], d)) { *state = "skipped"; return known[i].name; }
    }
    return NULL;
}

/* One start at a time: layers start their drivers from tasks of their own (the display server its input devices).
 * A driver that hangs keeps its task, which must not write here any more. */
static struct rmutex start_lock = RMUTEX_INIT;
static struct starting {
    struct module *m;
    sem_t ready;
    uint32_t serial;
    bool returned, ok;
} starting[MODULES_MAX];

static void module_lost(const struct module *m);

static void start_task(void *arg)
{
    struct starting *s = arg;
    s->serial = current_task->serial;
    sem_post(&s->ready);
    s->ok = s->m->driver->start();
    __sync_synchronize();       /* what it registered is seen before `failed` is read; the loader does the reverse */
    if (s->m->failed) module_lost(s->m);        /* too late, and given up: what it registered since is not used either */
    __atomic_store_n(&s->returned, true, __ATOMIC_RELEASE);
}

/* What the kernel would still call in it, or wait for. The tables lie in the module's own bytes. Also
 * called by the trap handler: plain stores and wake-ups only. */
static void module_lost(const struct module *m)
{
    const void *at = (const void *)(uintptr_t)m->text;
    gpu_module_lost(at, m->size);
    display_module_lost(at, m->size);
    commands_module_lost(at, m->size);
#ifdef CONFIG_AUDIO
    igd_audio_module_lost(at, m->size);
#endif
#ifdef IGD_GUARD
    /* it may still write to memory. A task that is inside the driver now may end its work and call the GPU safe. */
    if (m->driver->kind == DRIVER_GPU) igd_guard_gpu_lost();
#endif
}

static bool start(struct module *m)
{
    struct starting *s = &starting[m - loaded];
    const char *name = m->driver->name;
    m->tried = true;
    s->m = m;
    sem_init(&s->ready, 0);
    int id = task_create("driver", start_task, s, 16384, 3, NULL);
    if (id < 0) { kprintf("[module] %s: no task to start it in\n", name); return false; }
    sem_wait(&s->ready);
    (void)task_wait(id, s->serial, NULL, START_MS);
    if (__atomic_load_n(&s->returned, __ATOMIC_ACQUIRE)) {
        m->started = s->ok;
        if (m->started) kprintf("[module] %s started%s\n", name, m->installed ? " (installed module)" : "");
        return m->started;
    }
    m->failed = true;
    __sync_synchronize();               /* before the look at what it registered: gpu_register() */
    module_lost(m);                     /* one that hangs has not faulted, and may have registered */
    kprintf("[module] %s: its driver faulted or hangs, the device is not used\n", name);
    give_up(m);
    return false;
}

bool module_given_up(const void *at)
{
    uint64_t a = (uint64_t)(uintptr_t)at;
    for (int i = 0; i < nloaded; i++)
        if (a >= loaded[i].text && a - loaded[i].text < loaded[i].size) return loaded[i].failed;
    return false;
}

/* An installed driver that did not start: no device, or a mistake in the new driver. The image's one tells which. */
static bool start_images(struct module *m, uint32_t kind)
{
    struct known *k = &known[m->of];
    if (!k->image_fits) return false;
    m->replaced = true;
    if (!load_from_image(m->of)) return false;
    struct module *old = &loaded[nloaded - 1];
    if (old->driver->kind != kind || !start(old)) return false;
    k->passed_over = "its driver did not start, the one of the system image did";
    kprintf("[module] %s: %s\n", k->name, k->passed_over);
    return true;
}

unsigned modules_start(uint32_t kind, uint32_t order, bool all)
{
    unsigned n = 0;
    if (!nloaded) return 0;             /* also before modules_init(): USB starts early for a root disk there */
    rmutex_lock(&start_lock);
    for (int i = 0; i < nloaded && (all || !n); i++) {
        struct module *m = &loaded[i];
        if (m->tried || m->driver->kind != kind || m->driver->order != order) continue;
        if (start(m) || (m->installed && !m->failed && start_images(m, kind))) n++;
    }
    rmutex_unlock(&start_lock);
    return n;
}

/* A driver also runs after its start function: a USB class driver gets its devices in the usb task. Trap handler,
 * interrupts off, plain stores only: the innermost module on the stack is the one to blame, also when the fault is
 * in a kernel function it called. Kernel code has no frame pointers, so every word of the stack that points into a
 * module's code counts. */
void modules_fault(uint64_t pc, uint64_t sp)
{
    uint64_t end = (uint64_t)(uintptr_t)current_task->stack + current_task->stack_size, at = (uint64_t)(uintptr_t)arena;
    if (!nloaded) return;
    if (sp < (uint64_t)(uintptr_t)current_task->stack || sp > end) sp = end;
    for (sp = (sp + 7) & ~7ull; ; sp += 8) {
        if (pc >= at && pc < at + arena_used) {
            for (int i = 0; i < nloaded; i++) {
                if (pc < loaded[i].text || pc >= loaded[i].text + loaded[i].text_size) continue;
                loaded[i].failed = true;
                module_lost(&loaded[i]);
                kprintf("    in the driver module %s\n", loaded[i].driver->name);
                sem_post(&trouble);
                return;
            }
        }
        if (sp + 8 > end) return;
        pc = *(const uint64_t *)(uintptr_t)sp;
    }
}

void driver_result(const char *name, bool ok)
{
    for (int i = 0; i < nloaded; i++) {
        if (loaded[i].replaced || strcmp(loaded[i].driver->name, name)) continue;
        if (ok) loaded[i].worked = true;
        else loaded[i].refused = true;
        sem_post(&trouble);
    }
}

/* For as long as the system runs. A driver that cannot use a device has until SETTLE_MS to take another one: some
 * have an interface that is not for it. */
static void settle_task(void *arg)
{
    uint32_t start = ticks;
    bool settled = false;
    (void)arg;
    for (;;) {
        uint32_t age = ticks - start;
        if (settled) sem_wait(&trouble);
        else if (age < SETTLE_MS) (void)sem_wait_timeout(&trouble, SETTLE_MS - age);
        bool now = !settled && ticks - start >= SETTLE_MS;
        settled |= now;
        for (int i = 0; i < nloaded; i++) {
            struct module *m = &loaded[i];
            if (!m->installed || __atomic_load_n(&m->settled, __ATOMIC_ACQUIRE)) continue;
            if (m->failed || (settled && m->refused && !m->worked)) give_up(m);
            else if (now) forget_tries(m->driver->name);
        }
    }
}

void modules_boot_done(void)
{
    bool any = false;
    for (int i = 0; i < nloaded; i++) any |= loaded[i].installed;
    if (any && task_create("modules", settle_task, NULL, 8192, 3, NULL) < 0)
        kprintf("[module] no task: this start counts as one that did not last\n");
}

/* ---- the command ---- */

/* What was installed (version) or removed (0) since the start, for /proc/modules. The lock is held for the table
 * only, never while a file is used. */
static struct change { char name[KMOD_NAME_MAX]; uint32_t version; } changes[CHANGES_MAX];
static int nchanges;
static struct rmutex changes_lock = RMUTEX_INIT;

static void note_change(const char *name, uint32_t version)
{
    rmutex_lock(&changes_lock);
    int i = 0;
    while (i < nchanges && strcmp(changes[i].name, name)) i++;
    if (i == CHANGES_MAX) {                 /* full: the oldest one goes */
        memmove(changes, changes + 1, sizeof(changes) - sizeof(changes[0]));
        i--;
    }
    if (i == nchanges) nchanges++;
    strlcpy(changes[i].name, name, sizeof(changes[i].name));
    changes[i].version = version;
    rmutex_unlock(&changes_lock);
}

/* What became of the module that was installed when the system started; *why: the reason, or "" */
static const char *installed_state(const struct known *k, const char **why)
{
    *why = k->passed_over ? k->passed_over : k->left_out ? k->left_out : "";
    if (k->passed_over) return "unused";
    for (int i = 0; i < nloaded; i++) {
        const struct module *m = &loaded[i];
        if (!m->installed || &known[m->of] != k) continue;
        return m->failed || (m->tried && !m->started) ? "failed" : m->started ? "started" : "loaded";
    }
    return "skipped";
}

static int proc_line(char *b, int max, const char *name, uint32_t version, const char *state, const char *why)
{
    int n = max > 0 ? ksnprintf(b, (size_t)max, "%s %u %s%s%s\n", name, (unsigned)version, state, why[0] ? " " : "", why) : 0;
    return n < max ? n : 0;                 /* a line that does not fit is left out */
}

/* /proc/modules: the interface of this kernel, then a line for each installed module (docs/driver-modules.md) */
int modules_proc(char *b, int max)
{
    char hex[65];
    pkg_key_hex(kmod_interface, hex);
    int n = ksnprintf(b, (size_t)max, "interface %s\n", hex);
    rmutex_lock(&changes_lock);
    for (int i = 0; i < nknown; i++) {
        bool changed = false;
        for (int c = 0; c < nchanges; c++) changed |= !strcmp(changes[c].name, known[i].name);
        if (!known[i].present || changed) continue;
        const char *why, *state = installed_state(&known[i], &why);
        n += proc_line(b + n, max - n, known[i].name, known[i].version, state, why);
    }
    for (int c = 0; c < nchanges; c++)
        n += proc_line(b + n, max - n, changes[c].name, changes[c].version, changes[c].version ? "installed" : "removed", "");
    rmutex_unlock(&changes_lock);
    return n;
}

/* What the running driver still does says nothing about the file that is there now */
static void file_changed(const char *name)
{
    for (int i = 0; i < nloaded; i++)
        if (!strcmp(loaded[i].driver->name, name)) __atomic_store_n(&loaded[i].settled, true, __ATOMIC_RELEASE);
    forget_tries(name);
}

/* May a module of this name be added? One that is there already is replaced. */
static bool room_for(const char *name)
{
    char file[KMOD_NAME_MAX + 8];
    struct vdirent e;
    int fd = vfs_opendir(DIR), n = 0;
    ksnprintf(file, sizeof(file), "%s.kmod", name);
    while (fd >= 0 && vfs_readdir(fd, &e) == 1) {
        size_t len = strlen(e.name);
        if (len < 6 || strcmp(e.name + len - 5, ".kmod") || !strcmp(e.name, file)) continue;
        e.name[len - 5] = 0;
        n += kmod_name_ok(e.name) && image_index(e.name) < 0;
    }
    if (fd >= 0) vfs_close(fd);
    return n < ADDED_MAX;
}

/* The administrator's consent to exactly this file, from this repository (include/session.h). root needs none. */
static bool consented(const uint8_t *file, size_t len, const struct kmod_header *h, const char *repo)
{
    if (!current_task->uid) return true;
    struct pkg_repo from = { .url = "" };
    for (int i = 0; repo[0] && strcmp(from.id, repo); i++) if (pkg_repo_get(i, &from)) return false;
    char target[SESSION_ADMIN_TARGET_MAX] = "sha256:";
    struct sha256 s;
    uint8_t d[32];
    sha256_init(&s);
    sha256_update(&s, file, len);
    sha256_final(&s, d);
    pkg_key_hex(d, target + 7);
    ksnprintf(target + 71, sizeof(target) - 71, " %u %s%s%s", (unsigned)h->version, h->name, repo[0] ? " " : "", from.url);
    return session_admin_use("driver-install", target) == 1;
}

static const char not_approved[] = "an administrator has not approved it";

/* The file is copied into kernel memory first: what is checked and approved is what is written. It is read with the
 * caller's rights. All about DIR is done as root, also the checks: for others it would look empty. */
static const char *install(const char *from, const char *repo, char name[KMOD_NAME_MAX])
{
    uint8_t *file;
    size_t len;
    struct kmod_keys keys;
    if (repo[0] && !repo_keys(repo, &keys)) return "no such repository";
    const char *why = read_file(from, &file, &len);
    if (why) return why;
    struct kmod m;
    char path[PATH_LEN], origin[PATH_LEN];
    struct vstat st;
    uint16_t caller = current_task->uid;
    current_task->uid = 0;
    why = kmod_open(file, len, kmod_interface, repo[0] ? &keys : NULL, &m);
    if (!why && m.vendor) repo = "";         /* the vendor's driver, wherever it was found */
    if (!why && linked(m.h.name)) why = "this driver is a part of the kernel";
    if (!why) why = version_ok(&m.h, image_index(m.h.name), repo);
    if (!why) {
        char was[PKG_REPO_ID_MAX];
        path_of(path, m.h.name, "kmod");
        repo_of(m.h.name, was);
        if (!vfs_stat(path, &st) && strcmp(was, repo)) why = "the installed one is from another source: remove it first";
    }
    if (!why && image_index(m.h.name) < 0 && !room_for(m.h.name)) why = "too many additional driver modules: remove one first";
    if (!why) {
        current_task->uid = caller;     /* the consent is this user's */
        if (!consented(file, len, &m.h, repo)) why = not_approved;
        current_task->uid = 0;
    }
    if (!why) {
        memcpy(name, m.h.name, KMOD_NAME_MAX);
        path_of(path, name, "kmod");
        path_of(origin, name, "repo");
        /* the source first: a module without it counts as the vendor's, and its signature then refuses it */
        bool noted = repo[0] ? save_file(origin, repo, strlen(repo)) : vfs_stat(origin, &st) || !vfs_remove(origin);
        if (!noted || !save_file(path, file, len)) why = "cannot write to " DIR;
        else {
            note_change(name, m.h.version);
            if (!save_highest(name, repo, m.h.version)) why = "it is installed, but its version could not be recorded";
        }
        file_changed(name);
    }
    current_task->uid = caller;
    kfree(file);
    return why;
}

static const char *uninstall(const char *name)
{
    char path[PATH_LEN];
    if (!kmod_name_ok(name)) return "no driver has such a name";
    if (current_task->uid && session_admin_use("driver-remove", name) != 1) return not_approved;
    uint16_t caller = current_task->uid;
    current_task->uid = 0;              /* the approval is the right to remove this one */
    const char *why = NULL;
    path_of(path, name, "kmod");
    if (vfs_remove(path)) why = "none is installed";
    else {
        path_of(path, name, "repo");
        (void)vfs_remove(path);
        note_change(name, 0);
        file_changed(name);
        if (vfs_sync()) why = "cannot write to the disk";
    }
    current_task->uid = caller;
    return why;
}

static void list(struct tty *t)
{
    for (const struct driver *const *d = __start_drivers; d < __stop_drivers; d++)
        tprintf(t, "%-12s part of the kernel\n", (*d)->name);
    for (int i = 0; i < nloaded; i++) {
        const struct module *m = &loaded[i];
        tprintf(t, "%-12s %-13s %4u KB  %s\n", m->driver->name, m->installed ? "installed" : "system image",
                (unsigned)(m->size / 1024), m->failed ? "faulted" : m->started ? "started" : m->tried ? "did not start" : "not needed");
    }
    for (int i = 0; i < nknown; i++)
        if (known[i].left_out) tprintf(t, "%-12s not loaded: %s%s%s\n", known[i].name, known[i].left_out,
                                       known[i].rival ? ": " : "", known[i].rival ? known[i].rival : "");
    for (int i = 0; i < nknown; i++)
        if (known[i].passed_over) tprintf(t, "%s: the installed module is not used: %s\n", known[i].name, known[i].passed_over);
}

const char *module_change(bool add, const char *what, const char *repo, char name[KMOD_NAME_MAX])
{
    if (__atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE)) return "another one is being installed";
    task_nokill_enter();
    const char *why = add ? install(what, repo, name) : uninstall(what);
    __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
    task_nokill_leave();
    return why;
}

int cmd_module(struct tty *t, int argc, char **argv)
{
    if (argc == 1) { list(t); return 0; }
    bool add = !strcmp(argv[1], "install");
    if (argc != 3 || (!add && strcmp(argv[1], "remove"))) return USAGE;
    char name[KMOD_NAME_MAX] = "";
    const char *why = module_change(add, argv[2], "", name);
    if (why) { tprintf(t, "module: %s\n", why); return 1; }
    if (add) tprintf(t, "%s is installed: the next start uses it, if it has a device here. \"module remove %s\" goes back\n", name, name);
    else tprintf(t, "%s is removed: the next start %s\n", argv[2],
                 image_index(argv[2]) < 0 ? "is without it" : "uses the one of the system image");
    return 0;
}
