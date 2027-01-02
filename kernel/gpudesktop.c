/* "gpudesktop": the GPU desktop at boot (docs/graphics/gpu-compositor.md, "At boot"), started by init after the display
 * server. Nothing of it runs unless the setting ui.gpu_desktop is on and the Intel driver has the screen. The CPU
 * desktop is what is shown whenever anything here does not go as it should. The composer is the one of the vendor's
 * package meo-vulkan, and this service alone gives a process the composer's role. While the setting is on and the
 * package is not there, it waits for it. Where it stands is /proc/gpudesktop.
 *
 * So far only short trials on one real PC (docs/graphics/gpu-compositor.md). */
#include "kernel.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "compose_gate.h"
#include "pkg.h"
#include "composer.h"
#include "display.h"
#include "gpu.h"
#include "gpu_desktop.h"
#include "igd_guard.h"
#include "proc.h"
#include "settings.h"
#include "splash.h"
#include "vfs.h"
#include "win.h"

/* A test image (COMPOSER_ROOT=1, or the test build) may also run a composer copied to the disk, as root */
#if defined(COMPOSER_ROOT) || defined(C3_TESTS)
#define DISK_COMPOSER   "/data/composer/composer"
#endif
#define COMPOSER_LOG    "/var/log/composer.log"
#define MARK_DIR        "/data/system"
#define MARK            MARK_DIR "/gpu-desktop.mark"
#define CHECK_MS        2000            /* the look at the vertical blanks */
#define SELFTEST_MS     60000
#define LOAD_MS         10000           /* for the composer to be loaded */
#define DISPLAY_MS      30000           /* the display server is looked at often for this long, then now and then */

/* The composer to start, and as whom */
struct composer_file {
    const char *path;
    struct proc_start start;
    uint32_t vcode;             /* of the package; 0: a composer from the disk */
};

/* What /proc/gpudesktop says. Written by the service alone, read by any program at any time; the reasons are string
 * literals, which stay. */
static enum gd_phase phase = GD_PHASE_NONE;
static const char *reason;

static void set_phase(enum gd_phase p, const char *why)
{
    __atomic_store_n(&reason, why, __ATOMIC_RELAXED);
    __atomic_store_n(&phase, p, __ATOMIC_RELEASE);
}

int gpudesktop_proc(char *b, int max)
{
    enum gd_phase p = __atomic_load_n(&phase, __ATOMIC_ACQUIRE);
    const char *why = __atomic_load_n(&reason, __ATOMIC_RELAXED);
    int n = ksnprintf(b, (size_t)max, "phase %s\nneeds " COMPOSER_PKG " %u %u\n", gd_phase_word(p),
                      (unsigned)COMPOSER_MIN_VCODE, (unsigned)COMPOSER_END_VCODE);
    if (why && n < max) n += ksnprintf(b + n, (size_t)(max - n), "why %s\n", why);
    return n;
}

/* The package's Vulkan driver description: Mesa's Venus on ARM64, ANV on amd64 */
#ifdef __aarch64__
#define ICD     "virtio_icd.json"
#else
#define ICD     "intel_icd.json"
#endif

/* The environment of the package's composer: nothing of a user's, the package's driver, no layers, no shader cache */
static const struct proc_start package_start = {
    .stdio = { NULL, COMPOSER_LOG, COMPOSER_LOG },
    .uid = COMPOSER_UID, .gid = COMPOSER_UID,
    .cwd = COMPOSER_PKG_DIR,
    .env = { "VK_DRIVER_FILES=" COMPOSER_PKG_DIR "/share/vulkan/icd.d/" ICD,
             "VK_LOADER_LAYERS_DISABLE=~all~", "MESA_SHADER_CACHE_DISABLE=true" },
    .mem_max = COMPOSER_MEM_MB * (1048576u / PAGE_SIZE),
    .helper = true,
    .composer = true,
};

/* The composer that may be started now: NULL and *out, or why there is none. Then *p is what is known of the package,
 * and *missing says that there is no package of the name at all. */
static const char *find_composer(struct composer_file *out, struct gd_package *p, bool *missing)
{
    *p = (struct gd_package){ 0 };
    *missing = false;
#ifdef DISK_COMPOSER
    struct vstat st;
    if (!vfs_stat(DISK_COMPOSER, &st)) {
        *out = (struct composer_file){ DISK_COMPOSER, { .stdio = { NULL, COMPOSER_LOG, COMPOSER_LOG }, .uid = -1, .gid = -1 }, 0 };
        return NULL;
    }
#endif
    struct pkg_info info;
    int found = pkg_info(COMPOSER_PKG, &info);
    p->installed = found == PKG_OK;
    *missing = found == PKG_E_NOTFOUND;
    if (p->installed) {
        p->vendor = pkg_signer_is_vendor(COMPOSER_PKG);
        p->vcode = info.vcode;
        p->roots_file = proc_file_is_roots(COMPOSER_PATH);
    }
    const char *no = gd_package_refusal(p);
    if (!no) *out = (struct composer_file){ COMPOSER_PATH, package_start, p->vcode };
    return no;
}

/* The composer's log is the one file it writes, opened for it before it starts */
static void log_for_composer(const struct composer_file *c)
{
    (void)vfs_mkdir("/var");
    (void)vfs_mkdir("/var/log");
    int fd = vfs_create(COMPOSER_LOG, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    if (fd >= 0) (void)vfs_close(fd);
    if (c->start.composer) (void)vfs_chown(COMPOSER_LOG, COMPOSER_UID, COMPOSER_UID);
}

/* The flips: on or off, and what the driver counts about them. False: the driver does not have the screen. */
static bool flips(bool set, bool on, uint32_t *frames, uint32_t *lost)
{
#ifdef COMPOSER_TEST_NOFLIP
    /* A test kernel on virtio-gpu, which has no page flips: it says so and goes on. No image of a machine is built
     * with this (Makefile). */
    static bool said;
    if (!said) kprintf("[gpu-desktop] COMPOSER_TEST_NOFLIP: a test kernel, no page flips\n");
    said = true;
    (void)set; (void)on; (void)frames; (void)lost;
    return true;
#endif
    /* A display driver without a render driver has nothing to flip to: its registers are left alone */
    return gpu_registered() && display_native_flips(set, on, frames, lost);
}

/* The mark is on the disk before the first access to the GPU, or there is no access */
static bool mark_write(uint32_t vcode)
{
    char text[80];
    int n = ksnprintf(text, sizeof(text), "the GPU desktop was being started\n");
    if (vcode) n += ksnprintf(text + n, sizeof(text) - (size_t)n, COMPOSER_PKG " %u\n", (unsigned)vcode);
    (void)vfs_mkdir(MARK_DIR);
    int fd = vfs_create(MARK, VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    if (fd < 0) return false;
    bool ok = vfs_write(fd, text, (uint32_t)n) == n && !vfs_fsync(fd);
    ok = !vfs_close(fd) && ok;
    return !vfs_sync() && ok;       /* the folder's entry too */
}

/* Is there a mark that holds back this version of the composer? One that cannot be read does. */
static bool mark_counts(uint32_t vcode)
{
    struct vstat st;
    int fd = vfs_open(MARK, VO_READ);
    if (fd < 0) return !vfs_stat(MARK, &st);
    char text[80];
    int n = vfs_read(fd, text, sizeof(text) - 1);
    (void)vfs_close(fd);
    text[n > 0 ? n : 0] = 0;
    return gd_mark_counts(text, vcode);
}

static void remove_mark(void)
{
    if (!vfs_remove(MARK)) (void)vfs_sync();
}

/* The desktop draws all of the screen again and again: with flips on every one of those is a flip of its real
 * buffers. No picture of the test's own appears. */
static bool vblanks_ok(void)
{
#ifdef COMPOSER_TEST_NOFLIP
    return true;                            /* there are no vertical blanks to count */
#endif
    uint32_t first, last, lost_before, lost_after;
    if (!flips(false, false, &first, &lost_before)) return false;
    for (int ms = 0; ms < CHECK_MS; ms += 100) { gui_redraw(); task_sleep(100); }
    if (!flips(false, false, &last, &lost_after)) return false;
    return lost_after == lost_before && last - first >= CHECK_MS / 1000 * 50;
}

/* The package's composer is checked and started with packages held, and they stay held until the new process is
 * there: an installer then finds it and ends it before it changes a file. 'generation': what was checked first. */
static int composer_spawn(const struct composer_file *c, const char *arg, uint32_t generation, uint32_t *serial)
{
    char path[64], word[16];
    strlcpy(path, c->path, sizeof(path));
    strlcpy(word, arg ? arg : "", sizeof(word));
    char *argv[] = { path, word, NULL };
    if (!c->start.composer) return proc_spawn(path, arg ? 2 : 1, argv, &c->start, NULL, serial);
    pkg_hold();
    int pid = -C3_EAGAIN;
    struct composer_file now;
    struct gd_package p;
    bool missing;
    if (pkg_generation() == generation && !find_composer(&now, &p, &missing) && now.start.composer)
        pid = proc_spawn(path, arg ? 2 : 1, argv, &c->start, NULL, serial);
    for (int ms = 0; pid >= 0 && ms < LOAD_MS && task_alive(pid, *serial); ms += 10) {
        uint32_t found;
        if (proc_find_app(COMPOSER_PKG, &found) >= 0 && found == *serial) break;
        task_sleep(10);
    }
    pkg_release();
    return pid;
}

/* The compute side, off screen: the composer's own comparison of its shader with the CPU */
static bool selftest_ok(const struct composer_file *c, uint32_t generation)
{
    uint32_t serial;
    int pid = composer_spawn(c, "selftest", generation, &serial);
    if (pid < 0) return false;
    struct task_exit how;
    if (task_wait(pid, serial, &how, SELFTEST_MS)) { task_kill(pid); return false; }
    return how.reason == EXIT_NORMAL && !how.code;
}

static void end_composer(int pid, uint32_t serial)
{
    if (pid > 0 && task_alive(pid, serial)) {
        task_kill(pid);
        struct task_exit how;
        (void)task_wait(pid, serial, &how, 5000);
    }
}

static bool wanted(void) { return setting_get_int("ui.gpu_desktop", 1) != 0; }

enum served {
    SERVED_FAILED,          /* the CPU desktop, until the package changes */
    SERVED_OFF,             /* the setting was turned off */
    SERVED_CHANGED,         /* a package was installed or removed: look again */
    SERVED_LOST,            /* the GPU: nothing until a restart */
};

/* Keep the composer running. 'generation': pkg_generation() when its file was checked. *why: why it failed. */
static enum served serve(const struct composer_file *c, uint32_t generation, const char **why)
{
    struct gd_state state = { 0 };
    uint32_t serial = 0;
    int pid = composer_spawn(c, NULL, generation, &serial);
    if (pid < 0) {
        kprintf("[gpu-desktop] the composer does not start (%d)\n", pid);
        *why = "the composer does not start";
        return SERVED_FAILED;
    }
    gd_started(&state, (uint32_t)millis());
    for (;;) {
        task_sleep(1000);
        enum served planned = !wanted() ? SERVED_OFF : pkg_generation() != generation ? SERVED_CHANGED : SERVED_FAILED;
        if (planned != SERVED_FAILED) {             /* what runs may no longer be what was checked */
            end_composer(pid, serial);
            remove_mark();                                  /* ended on purpose */
            return planned;
        }
        bool alive = task_alive(pid, serial), drawing = composer_ready();
        if (alive && drawing) set_phase(GD_PHASE_ON, NULL);
        enum gd_action a = gd_step(&state, (uint32_t)millis(), alive, drawing, igd_guard_kexec_refused());
        if (a == GD_WAIT) continue;
        if (a == GD_CLEAR_MARK) {
            remove_mark();
            kprintf("[gpu-desktop] on\n");
            continue;
        }
        end_composer(pid, serial);
        if (a == GD_STOP_LOST) {
            kprintf("[gpu-desktop] the GPU is lost: the CPU draws until a restart\n");
            return SERVED_LOST;
        }
        *why = "the composer does not draw";
        if (a != GD_RETRY) return SERVED_FAILED;
        set_phase(GD_PHASE_STARTING, NULL);
        kprintf("[gpu-desktop] the composer does not draw: one more try in %u s\n", GD_RETRY_MS / 1000);
        task_sleep(GD_RETRY_MS);
        if (igd_guard_kexec_refused()) return SERVED_LOST;
        /* a package that is being installed ends the composer before the generation moves */
        if (pkg_generation() != generation) { remove_mark(); return SERVED_CHANGED; }
        composer_forget_failures();
        pid = composer_spawn(c, NULL, generation, &serial);
        if (pid < 0) {
            *why = "the composer does not start";
            return pkg_generation() != generation ? SERVED_CHANGED : SERVED_FAILED;
        }
        gd_started(&state, (uint32_t)millis());
    }
}

/* Flips on, the compute check, then the composer for as long as it may run. *why: why it failed. */
static enum served run(const struct composer_file *c, uint32_t generation, const char **why)
{
    set_phase(GD_PHASE_STARTING, NULL);
    if (!mark_write(c->vcode)) {
        kprintf("[gpu-desktop] not started: the mark cannot be written\n");
        *why = "the mark cannot be written";
        return SERVED_FAILED;
    }
    log_for_composer(c);
    enum served how = SERVED_FAILED;
    if (!flips(true, true, NULL, NULL) || !vblanks_ok()) {
        kprintf("[gpu-desktop] not started: the page flips do not work\n");
        *why = "the page flips do not work";
    } else if (!selftest_ok(c, generation)) {
        kprintf("[gpu-desktop] not started: the compute check failed\n");
        *why = "the compute check failed";
    } else {
        composer_forget_failures();
        how = serve(c, generation, why);
    }
    if (how != SERVED_LOST && !igd_guard_kexec_refused()) (void)flips(true, false, NULL, NULL);
    return how;
}

/* The display server opens the driver's screen when it starts, which takes seconds and may still go on when init
 * starts this service: only after that is it known who has the screen. Without any screen it is never ready. */
static void wait_for_display_server(void)
{
    for (uint32_t ms = 0; wanted() && !win_available(); ) {
        uint32_t nap = ms < DISPLAY_MS ? 100 : GD_WAIT_MS;
        task_sleep(nap);
        ms += nap;
    }
}

APP_DEFINE(gpudesktop, "", "start the GPU desktop (a service; setting ui.gpu_desktop)", CMD_ROOT | CMD_SERVICE, 0)
{
    (void)argc;
    (void)argv;
    if (gpu_registered()) wait_for_display_server();        /* drivers register before the services start */
    if (!wanted()) { set_phase(GD_PHASE_OFF, NULL); return 0; }
    if (!flips(false, false, NULL, NULL)) { kprintf("[gpu-desktop] not started: no Intel GPU was taken\n"); return 0; }
    const char *said = NULL;
    uint32_t failed_at = 0;
    bool failed = false;
    while (wanted()) {
        uint32_t generation = pkg_generation();
        struct composer_file c;
        struct gd_package p;
        bool missing;
        /* after a failure nothing is tried until another package is there */
        if (failed && generation == failed_at) { task_sleep(GD_WAIT_MS); continue; }
        const char *no = find_composer(&c, &p, &missing);
        /* without the package there is nothing the mark could hold back: a new install is tried */
        if (missing) remove_mark();
        enum gd_phase at = no ? gd_package_phase(&p) : GD_PHASE_BLOCKED;
        no = gd_refusal(true, true, no, !no && mark_counts(c.vcode));
        if (no) {
            set_phase(at, no);
            if (no != said) kprintf("[gpu-desktop] not started: %s\n", no);
            said = no;
            task_sleep(GD_WAIT_MS);
            continue;
        }
        said = NULL;
        const char *why = NULL;
        enum served how = run(&c, generation, &why);
        if (how == SERVED_LOST) { set_phase(GD_PHASE_LOST, "the GPU is lost"); return 1; }
        if (how == SERVED_FAILED) set_phase(GD_PHASE_BLOCKED, why);
        failed = how == SERVED_FAILED;
        failed_at = generation;
    }
    set_phase(GD_PHASE_OFF, NULL);
    return 0;
}
