/* "No driver found": one notice after a sign-in for the devices that have none and were not mentioned before. It
 * promises no driver: only Software knows whether there is one (docs/drivers/missing-drivers.md). */
#include "kernel.h"
#include "c3os.h"
#include "driver.h"
#include "driver_notice.h"
#include "notify.h"
#include "session.h"
#include "vfs.h"
#include "win.h"

#define DIR       "/data/system/drivers"
#define FILE_PATH DIR "/noticed"
#define SETTLE_MS 30000             /* from the start of the system: some drivers take their device late */
#define RETRY_MS  2000

static char noticed[NOTICED_SIZE];  /* also what is remembered when the disk cannot be written */
static bool have_read, running;
static int asked_uid;               /* who signed in last, and how many sign-ins there were */
static unsigned asked;

static void read_noticed(void)
{
    int fd = vfs_open(FILE_PATH, VO_READ), n;
    size_t got = 0;
    while (fd >= 0 && got < sizeof(noticed) - 1 &&
           (n = vfs_read(fd, noticed + got, (uint32_t)(sizeof(noticed) - 1 - got))) > 0) got += (size_t)n;
    if (fd >= 0) vfs_close(fd);
    noticed[got] = 0;
    have_read = true;
}

static void write_noticed(void)
{
    (void)vfs_mkdir("/data");           /* a fresh disk has none */
    (void)vfs_mkdir("/data/system");
    (void)vfs_mkdir_mode(DIR, 0700);
    int fd = vfs_create(FILE_PATH ".new", VO_WRITE | VO_CREAT | VO_TRUNC, 0600);
    int len = (int)strlen(noticed), r = fd < 0 ? fd : 0;
    if (fd >= 0) {
        int n = vfs_write(fd, noticed, (uint32_t)len), c = vfs_close(fd);
        r = n < 0 ? n : n != len ? VE_IO : c;
    }
    if (!r) r = vfs_rename(FILE_PATH ".new", FILE_PATH);
    if (r) kprintf("[driver] cannot remember which devices were mentioned: %d\n", r);
}

/* In the display server's task, like a click on the notice itself, which starts the app the same way */
static void answered(uint32_t id, int action, void *ctx)
{
    (void)id;
    (void)ctx;
    if (action == 0) (void)win_launch("software --drivers");
}

static int post(const struct missing_device *d, unsigned n)
{
    char body[NOTIFY_BODY_MAX];
    if (n > 1) ksnprintf(body, sizeof(body), "%s and %u more", d->kind, n - 1);
    else strlcpy(body, d->kind, sizeof(body));
    return notify_post_ex(&(struct notify_req){ .app = "software", .system = true, .kind = NOTIFY_WARNING,
                                                .title = "No driver found", .body = body, .action = { "Open Software" },
                                                .open_args = "--drivers", .on_action = answered }, NULL);
}

static void look(int uid)
{
    struct missing_device *all = kmalloc(MISSING_MAX * sizeof(*all));
    char *text = kmalloc(HARDWARE_PROC_SIZE);
    unsigned n = 0, fresh = 0;
    if (all && text) {
        (void)hardware_proc(text, HARDWARE_PROC_SIZE);
        n = missing_devices(text, all, MISSING_MAX);
    }
    kfree(text);
    if (!have_read) read_noticed();
    for (unsigned i = 0; i < n; i++) if (!noticed_has(noticed, all[i].id)) all[fresh++] = all[i];
    while (fresh) {
        while (session_uid() == uid && session_state() != SESSION_ACTIVE) task_sleep(RETRY_MS);
        if (session_uid() != uid) break;
        int r = post(all, fresh);
        if (r == NOTIFY_FULL) { task_sleep(RETRY_MS); continue; }
        if (r != NOTIFY_OK) break;          /* muted: nothing was said, so nothing is remembered */
        for (unsigned i = 0; i < fresh; i++) noticed_add(noticed, all[i].id);
        write_noticed();
        break;
    }
    kfree(all);
}

/* A sign-in while the task waits or looks is not lost: it counts in `asked`, and the task looks once more. */
static void notice_task(void *arg)
{
    (void)arg;
    unsigned seen;
    current_task->uid = current_task->gid = 0;      /* made by the sign-in with the user's rights; the file is the system's */
    do {
        uint32_t now = millis();
        if (now < SETTLE_MS) task_sleep(SETTLE_MS - now);
        seen = __atomic_load_n(&asked, __ATOMIC_SEQ_CST);
        int uid = __atomic_load_n(&asked_uid, __ATOMIC_SEQ_CST);
        if (session_uid() == uid) look(uid);
        __atomic_store_n(&running, false, __ATOMIC_SEQ_CST);
    } while (__atomic_load_n(&asked, __ATOMIC_SEQ_CST) != seen && !__atomic_exchange_n(&running, true, __ATOMIC_SEQ_CST));
}

void driver_notice_session(int uid)
{
    __atomic_store_n(&asked_uid, uid, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&asked, 1, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&running, true, __ATOMIC_SEQ_CST)) return;
    if (task_create("drvnotice", notice_task, NULL, 8192, 3, NULL) < 0)
        __atomic_store_n(&running, false, __ATOMIC_SEQ_CST);
}
