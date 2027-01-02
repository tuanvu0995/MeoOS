/* System settings registry (include/settings.h). Saved as "key=value" lines in /etc/settings.conf. */
#include "c3os.h"
#include "clock.h"
#include "tz.h"
#include "settings.h"
#include "users.h"
#include "uitheme.h"
#include "hal.h"
#include "pointer.h"
#include "trackpad.h"
#include "audio.h"
#include "cpupower.h"

#define MAX_SET 64
#define SCONF "/etc/settings.conf"
#define SVAL_MAX 256                                        /* bytes of a string value, with the terminating 0 */
#define SLINE_MAX (SETTINGS_KEY_MAX + SVAL_MAX)             /* longest line: key, '=', value, newline */
#define SCONF_MAX (MAX_SET * SLINE_MAX + 1)                 /* the whole file with every entry at its longest */
#define SAVE_QUIET_MS 300                                   /* a change is saved after this long without another one */

enum { S_INT, S_BOOL, S_STR };
struct def { const char *key; int type; int def, min, max; const char *sdef; };

/* The keys the system itself uses. Everything else is free-form. */
static const struct def defs[] = {
    { "fs.writeback",         S_BOOL, 0, 0, 1,  NULL },       /* write() kept in memory for a while (vfs-and-senfs.md) */
    { "fs.writeback.off",     S_STR,  0, 0, 0,  "" },         /* mount points that write through, ':' between */
    { "ui.dark",              S_BOOL, 0, 0, 1,  NULL },
    { "ui.scale",             S_INT, 100, 90, 150, NULL },    /* percent: 90 100 125 150, else 100 (include/winscale.h) */
    { "ui.accent",            S_INT,  0, 0, 6,  NULL },       /* 0 pink 1 blue 2 teal 3 green 4 yellow 5 red 6 graphite */
    { "ui.wallpaper",         S_INT,  0, 0, 4,  NULL },       /* 0 dusk 1 ocean 2 forest 3 sunset 4 graphite */
    { "ui.animations",        S_BOOL, 1, 0, 1,  NULL },       /* window transitions, the dock icon of a starting app (include/anim.h) */
    { "ui.gpu_desktop",       S_BOOL, 1, 0, 1,  NULL },       /* the composer at boot (kernel/gpudesktop.c); on by default */
    { "menubar.clock24",      S_BOOL, 1, 0, 1,  NULL },
    { "time.zone",            S_STR,  0, 0, 0,  TIME_ZONE_DEFAULT },   /* as /etc/timezone: a zone name or a fixed offset */
    { "time.auto",            S_BOOL, 1, 0, 1,  NULL },       /* set the clock from the time server (net/ntp.c) */
    { "time.city",            S_STR,  0, 0, 0,  "" },         /* which city of that zone was chosen (System Settings) */
    { "input.method",         S_STR,  0, 0, 0,  "en" },       /* id of the active input method (include/inputmethod.h) */
    { "trash.autoclean",      S_BOOL, 1, 0, 1,  NULL },       /* remove items from the Trash after 30 days (docs/system/trash.md) */
    { "keyboard.leader_alt",  S_BOOL, 0, 0, 1,  NULL },       /* Alt is the Leader key, the logo key is Alt */
    /* Key repeat, the Caps Lock key (0 Caps Lock, 1 Ctrl, 2 Esc, 3 nothing) and the user's shortcuts
     * (include/hotkeys.h): applied by the display server */
    { "keyboard.repeat",      S_BOOL, 1, 0, 1,  NULL },
    { "keyboard.repeat_delay_ms", S_INT, 400, 200, 2000, NULL },
    { "keyboard.repeat_rate", S_INT,  30, 2, 50, NULL },      /* characters a second */
    { "keyboard.caps_lock",   S_INT,  0, 0, 3,  NULL },
    { "keyboard.shortcuts",   S_STR,  0, 0, 0,  "" },
    { "cpu.idle",             S_STR,  0, 0, 0,  "auto" },     /* auto, deep or light: how idle cores wait (docs/platforms/cpu-power.md) */
    /* Mouse (include/pointer.h, docs/ui/pointer.md): applied by the display server */
    { PTR_KEY_SPEED,          S_INT,  PTR_SPEED_DEF,  PTR_MOVE_MIN,   PTR_SPEED_MAX,  NULL },   /* percent, relative pointers only */
    { PTR_KEY_ACCEL,          S_BOOL, PTR_ACCEL_DEF, 0, 1,  NULL },
    { PTR_KEY_SCROLL_SPEED,   S_INT,  PTR_SPEED_DEF,  PTR_SPEED_MIN,  PTR_SPEED_MAX,  NULL },   /* percent */
    { PTR_KEY_DOUBLE_MS,      S_INT,  PTR_DOUBLE_DEF, PTR_DOUBLE_MIN, PTR_DOUBLE_MAX, NULL },   /* milliseconds */
    { PTR_KEY_NATURAL,        S_BOOL, 0, 0, 1,  NULL },
    { PTR_KEY_SWAP,           S_BOOL, 0, 0, 1,  NULL },
    { "keyboard.fn_keys",     S_BOOL, 0, 0, 1,  NULL },       /* Apple keyboards: F1-F12 are plain without Fn */
    { TRACKPAD_KEY_SPEED,     S_INT,  TRACKPAD_SPEED_DEF, TRACKPAD_SPEED_MIN, TRACKPAD_SPEED_MAX, NULL },   /* percent */
    { TRACKPAD_KEY_NATURAL,   S_BOOL, 1, 0, 1,  NULL },
    { TRACKPAD_KEY_TAP,       S_BOOL, 1, 0, 1,  NULL },
#ifdef CONFIG_AUDIO                                           /* read by audio/audio.c (docs/system/audio-design.md) */
    { "sound.output.volume",  S_INT,  AUDIO_DEFAULT_VOLUME, 0, 100, NULL },
    { "sound.output.mute",    S_BOOL, 0, 0, 1,  NULL },
    { "sound.output.balance", S_INT,  0, -50, 50, NULL },     /* negative: to the left */
    { "sound.input.volume",   S_INT,  80, 0, 100, NULL },
    { "sound.alert.volume",   S_INT,  70, 0, 100, NULL },
    { "sound.alert.notifications", S_BOOL, 1, 0, 1, NULL }, /* a posted notification plays a sound */
    { "sound.output.device",  S_STR,  0, 0, 0,  "auto" },     /* or "speakers", "headphones", "monitor" */
    { "sound.output.hdmi",    S_BOOL, 1, 0, 1,  NULL },     /* off: the graphics unit is never asked for sound */
    { "sound.input.device",   S_STR,  0, 0, 0,  "auto" },     /* "test": /dev/dsp records the kernel's 440 Hz tone */
#endif
    { "wifi.on",              S_BOOL, 1, 0, 1,  NULL },       /* the Wi-Fi switch (docs/drivers/wifi.md) */
    { "wifi.ask",             S_BOOL, 1, 0, 1,  NULL },       /* 0: join open networks by itself */
    { "dock.edge",            S_INT,  1, 0, 2,  NULL },       /* 0 left, 1 bottom, 2 right (docs/ui/dock.md) */
    { "dock.size",            S_INT,  1, 0, 1,  NULL },       /* 0 small, 1 normal */
    { "dock.hide",            S_INT,  1, 0, 2,  NULL },       /* 0 never, 1 while a window is maximised, 2 always */
    { "dock.apps",            S_STR,  0, 0, 0,  "explorer,terminal,prefs,taskmgr" },   /* kept apps: ids, comma separated */
    { "desktop.icon_size",    S_INT,  0, 0, 2,  NULL },       /* 0 small, 1 normal, 2 large (docs/ui/desktop.md) */
    { "desktop.show_icons",   S_BOOL, 1, 0, 1,  NULL },
    { "desktop.sort",         S_INT,  0, 0, 2,  NULL },       /* name, type, size */
    { "desktop.wallpaper",    S_INT,  0, 0, 5,  NULL },       /* 0-3 built-in pictures, 4 none, 5 own file */
    { "desktop.wallpaper_position", S_INT, 0, 0, 2, NULL },   /* fill, fit, centre */
    { "desktop.wallpaper_own", S_INT, 0, 0, 0x7FFFFFFF, NULL },  /* goes up when another own picture is taken */
    { "session.autostart",    S_STR,  0, 0, 0,  "" },       /* system apps started after signing in: names, comma separated ("" = none) */
    { "session.idle_lock_min", S_INT,  10, 0, 240, NULL },     /* minutes without input before the screen locks; 0 = never */
};
#define NDEFS ((int)(sizeof(defs) / sizeof(defs[0])))

struct entry { char key[SETTINGS_KEY_MAX]; uint8_t type; int ival; char sval[SVAL_MAX]; uint32_t changed; bool used; };

static struct entry tab[MAX_SET];
static struct rmutex lock = RMUTEX_INIT;
static volatile uint32_t version = 1;
static bool loaded, dirty;
static uint32_t dirty_since_ms;
static sem_t pending;                          /* posted when dirty goes from false to true: wakes settingsd */

static const struct def *find_def(const char *key)
{
    for (int i = 0; i < NDEFS; i++) if (!strcmp(defs[i].key, key)) return &defs[i];
    return NULL;
}

static struct entry *find(const char *key)
{
    for (int i = 0; i < MAX_SET; i++) if (tab[i].used && !strcmp(tab[i].key, key)) return &tab[i];
    return NULL;
}

static struct entry *make(const char *key, int type)
{
    struct entry *e = find(key);
    if (e) return e;
    if (strlen(key) >= sizeof(e->key)) return NULL;
    for (int i = 0; i < MAX_SET; i++) if (!tab[i].used) {
        memset(&tab[i], 0, sizeof(tab[i]));
        tab[i].used = true;
        tab[i].type = (uint8_t)type;
        strlcpy(tab[i].key, key, sizeof(tab[i].key));
        return &tab[i];
    }
    return NULL;
}

static void apply_side_effects(const char *key)
{
    if (!strcmp(key, "time.zone")) {
        char z[48];
        if (setting_get_str("time.zone", z, sizeof(z)) > 0) {
            file_write("/etc/timezone", z, (int)strlen(z));
            time_zone_reload();
        }
    }
    if (!strcmp(key, "time.auto")) time_sync_now();
    if (!strcmp(key, "cpu.idle")) cpu_idle_setting();
}

/* The file belongs to root and nobody else may read it (mode 0600): it is the registry of every app's and
 * the system's settings, and only this file reads or writes it. Settings are loaded and saved from whatever
 * task happens to need them, so these file operations are done as root. */
static uint16_t as_root(void) { uint16_t u = current_task->uid; current_task->uid = 0; return u; }

/* Make sure the file exists as root's and closed to others before anything is written into it (a file left
 * by an older system is 0644: corrected here, at the first load and before every save) */
static void secure_file(const char *path, bool create)
{
    struct vstat st;
    if (vfs_stat(path, &st)) {
        if (!create) return;
        int fd = vfs_create(path, VO_WRITE | VO_CREAT, 0600);
        if (fd < 0) return;
        vfs_close(fd);
    } else if (st.uid == 0 && st.gid == 0 && st.mode == 0600) return;
    vfs_chown(path, 0, 0);
    vfs_chmod(path, 0600);
}

static void load(void)
{
    rmutex_lock(&lock);
    if (loaded) { rmutex_unlock(&lock); return; }
    loaded = true;
    static char buf[SCONF_MAX];
    uint16_t uid = as_root();
    vfs_remove(SCONF ".new");           /* left by a power cut during a save; the good file is SCONF */
    secure_file(SCONF, false);
    int n = file_read(SCONF, buf, sizeof(buf) - 1);
    current_task->uid = uid;
    if (n > 0) {
        buf[n] = 0;
        for (char *line = buf; *line; ) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            char *eq = strchr(line, '=');
            if (eq && eq != line) {
                *eq = 0;
                const struct def *d = find_def(line);
                struct entry *e = make(line, d ? d->type : (eq[1] >= '0' && eq[1] <= '9' ? S_INT : S_STR));
                if (e) {
                    if (e->type == S_STR) strlcpy(e->sval, eq + 1, sizeof(e->sval));
                    else e->ival = atoi(eq + 1);
                }
            }
            if (!nl) break;
            line = nl + 1;
        }
    }
    rmutex_unlock(&lock);
    cpu_idle_setting();                 /* the first point at which the setting can be known */
}

/* Write the table to SCONF. One save at a time (save_lock): the text buffer is shared, and settings_flush()
 * must be able to wait for a save that settingsd has already started. The file is replaced through a
 * temporary file and a rename, so a power cut leaves the old file or the new one, never a part of one. */
static struct rmutex save_lock = RMUTEX_INIT;

/* Write the whole text to path and report success only when every byte was written AND the close, which is
 * where the filesystem commits the file, succeeded. (file_write() does not report a failed close.) */
static int write_whole(const char *path, const char *text, int len)
{
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return fd;
    int n = vfs_write(fd, text, (uint32_t)len);
    int c = vfs_close(fd);
    if (n != len) return n < 0 ? n : VE_NOSPC;
    return c < 0 ? c : 0;
}

static bool unsaved;                    /* the last save failed: the table is newer than the file */

static void save(void)
{
    static char out[SCONF_MAX];
    int n = 0;
    rmutex_lock(&save_lock);
    rmutex_lock(&lock);
    for (int i = 0; i < MAX_SET && n < (int)sizeof(out) - SLINE_MAX; i++) {
        if (!tab[i].used) continue;
        if (tab[i].type == S_STR) n += ksnprintf(out + n, sizeof(out) - (size_t)n, "%s=%s\n", tab[i].key, tab[i].sval);
        else n += ksnprintf(out + n, sizeof(out) - (size_t)n, "%s=%d\n", tab[i].key, tab[i].ival);
    }
    dirty = false;
    rmutex_unlock(&lock);
    uint16_t uid = as_root();
    secure_file(SCONF ".new", true);    /* first, so the content never sits in a file others can read */
    /* renamed over the good file only when the new one is complete and committed */
    int err = write_whole(SCONF ".new", out, n);
    if (!err) err = vfs_rename(SCONF ".new", SCONF);
    if (!err) err = vfs_sync();         /* reported as saved: on the disk */
    unsaved = err != 0;
    if (err) {
        vfs_remove(SCONF ".new");           /* a full disk or an error: the old file stays as it was */
        kprintf("[settings] cannot write %s (error %d): the change is not saved yet\n", SCONF, err);
    }
    current_task->uid = uid;
    rmutex_unlock(&save_lock);
}

int setting_get_int(const char *key, int def)
{
    load();
    rmutex_lock(&lock);
    struct entry *e = find(key);
    int v;
    if (e && e->type != S_STR) v = e->ival;
    else {
        const struct def *d = find_def(key);
        v = !d || d->type == S_STR ? def : d->def;
    }
    rmutex_unlock(&lock);
    return v;
}

int setting_get_str(const char *key, char *buf, int max)
{
    load();
    rmutex_lock(&lock);
    struct entry *e = find(key);
    const char *s = NULL;
    if (e && e->type == S_STR) s = e->sval;
    else { const struct def *d = find_def(key); if (d && d->type == S_STR) s = d->sdef; }
    int n = -1;
    if (s) { strlcpy(buf, s, (size_t)max); n = (int)strlen(buf); }
    rmutex_unlock(&lock);
    return n;
}

static int set_common(const char *key, int is_str, int iv, const char *sv)
{
    if (strlen(key) >= SETTINGS_KEY_MAX) return SETTINGS_E_KEY_LONG;
    load();
    const struct def *d = find_def(key);
    if (d && ((d->type == S_STR) != (is_str != 0))) return -1;
    if (d && !is_str && (iv < d->min || iv > d->max)) return -1;
    rmutex_lock(&lock);
    struct entry *e = make(key, d ? d->type : (is_str ? S_STR : S_INT));
    if (!e) { rmutex_unlock(&lock); return -1; }
    bool same = is_str ? !strcmp(e->sval, sv) : e->ival == iv;
    if (!same || !e->changed) {
        if (is_str) strlcpy(e->sval, sv, sizeof(e->sval)); else e->ival = iv;
        e->changed = ++version;
        dirty_since_ms = millis();
        if (!dirty) { dirty = true; sem_post(&pending); }
    }
    rmutex_unlock(&lock);
    if (gui_wake) gui_wake();
    if (!same) apply_side_effects(key);
    return 0;
}

int setting_set_int(const char *key, int value) { return set_common(key, 0, value, NULL); }
int setting_set_str(const char *key, const char *value) { return set_common(key, 1, 0, value); }
uint32_t settings_version(void) { return version; }

uint32_t setting_changed(const char *key)
{
    load();
    rmutex_lock(&lock);
    struct entry *e = find(key);
    uint32_t v = e ? e->changed : 0;
    rmutex_unlock(&lock);
    return v;
}

/* Write pending changes now and return when they are on disk, so the caller (system_shutdown) can close the
 * filesystem right after. Holding save_lock also waits for a save that settingsd is in the middle of; a save
 * that failed, then or now, is tried once more. */
void settings_flush(void)
{
    load();
    rmutex_lock(&save_lock);
    for (int attempt = 0; attempt < 2 && (dirty || unsaved); attempt++) save();
    rmutex_unlock(&save_lock);
}

void settings_reset(void)
{
    load();
    rmutex_lock(&lock);
    memset(tab, 0, sizeof(tab));
    version++;
    dirty = false;
    rmutex_unlock(&lock);
    if (gui_wake) gui_wake();
    vfs_remove(SCONF);
    apply_side_effects("time.zone");
    apply_side_effects("time.auto");
}

int settings_list(int index, char *key, int max)
{
    load();
    int seen = 0, r = -1;
    rmutex_lock(&lock);
    for (int i = 0; i < NDEFS && r < 0; i++) if (seen++ == index) { strlcpy(key, defs[i].key, (size_t)max); r = 0; }
    for (int i = 0; i < MAX_SET && r < 0; i++)
        if (tab[i].used && !find_def(tab[i].key) && seen++ == index) { strlcpy(key, tab[i].key, (size_t)max); r = 0; }
    rmutex_unlock(&lock);
    return r;
}

uint32_t setting_accent_for(int idx)
{
    static const uint32_t dark[] = UI_ACCENTS_DARK, light[] = UI_ACCENTS_LIGHT;
    if (idx < 0 || idx > 6) idx = 0;
    return setting_get_int("ui.dark", 0) ? dark[idx] : light[idx];
}

uint32_t setting_accent_rgb(void) { return setting_accent_for(setting_get_int("ui.accent", 0)); }

/* Writes changes to disk shortly after they stop (a slider drag changes a value many times a second). Sleeps
 * on `pending` while there is nothing to write, so an idle system is not woken. It looks at `dirty` before it
 * sleeps: a restarted service may find a change whose post the one before it already took. */
SERVICE(settingsd, "saves system settings")
{
    app_background();
    for (;;) {
        while (dirty) {
            uint32_t since = dirty_since_ms;            /* read before the clock: another core may set it */
            uint32_t quiet = millis() - since;
            if (quiet > SAVE_QUIET_MS) save();
            else task_sleep(SAVE_QUIET_MS + 1 - quiet);
        }
        sem_wait(&pending);
    }
    return 0;                               /* not reached */
}

/* settings list | get <key> | set <key> <value> | reset: command line access to the same registry */
APP(settings, "list | get <key> | set <key> <value> | reset", "system settings")
{
    char buf[64];
    if (argc >= 2 && !strcmp(argv[1], "list")) {
        char k[SETTINGS_KEY_MAX];
        for (int i = 0; settings_list(i, k, sizeof(k)) == 0; i++) {
            if (setting_get_str(k, buf, sizeof(buf)) >= 0) printf("%s = %s\n", k, buf);
            else printf("%s = %d\n", k, setting_get_int(k, 0));
        }
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "get")) {
        if (setting_get_str(argv[2], buf, sizeof(buf)) >= 0) printf("%s\n", buf);
        else printf("%d\n", setting_get_int(argv[2], 0));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "set")) {
        int v;
        bool num = argv[3][0] && (argv[3][0] == '-' || (argv[3][0] >= '0' && argv[3][0] <= '9')) && strchr(argv[3], ':') == NULL
                   && argv[3][0] != '+';
        int r = num ? setting_set_int(argv[2], (v = atoi(argv[3]))) : setting_set_str(argv[2], argv[3]);
        if (r == SETTINGS_E_KEY_LONG) {
            printf("settings: key too long (at most %d characters)\n", SETTINGS_KEY_MAX - 1);
            return 1;
        }
        if (r < 0) { printf("settings: cannot set %s (wrong type or out of range)\n", argv[2]); return 1; }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "reset")) { settings_reset(); return 0; }
    return USAGE;
}

/* ---- helpers for the System Settings app (things that are not plain key/value settings) ---- */

/* The time zone table of the system image (include/tz.h), for a program that lets somebody choose a zone:
 * copies at most max bytes and returns the size of the whole table. */
int sys_tz_table(void *buf, int max)
{
    size_t len;
    const void *data = tz_builtin(&len);
    if (max > 0) memcpy(buf, data, len < (size_t)max ? len : (size_t)max);
    return (int)len;
}

/* Set the clock from "YYYY-MM-DD HH:MM[:SS]" given in local time. 0 or -1. */
int sys_set_time_local(const char *text)
{
    struct datetime d;
    uint32_t when;
    if (!date_parse(text, &d) || !date_to_time(&d, &when) || d.year < 2000 || d.year > 2099) return -1;
    if (!time_from_local(when, &when)) return -1;
    time_set(when);
    return 0;
}

/* Restart (restart != 0) or switch off the machine, settings saved first. 0 is never seen: it does not return. */
int sys_power(int restart)
{
    system_shutdown(restart != 0);      /* kernel/power.c: settings, the log and open files are written first */
}

/* As sys_power(), asking the open apps and the person first. 0, or it does not return. */
int sys_power_request(int restart)
{
    system_shutdown_request(restart != 0);
    return 0;
}

int sys_user_add(const char *name)
{
    struct user u;
    return user_add(name, &u);
}

/* Remove an account. Who may, and delete_secrets: see user_delete() in include/users.h. */
int sys_user_delete(const char *name, int delete_secrets)
{
    return user_delete(name, delete_secrets != 0);
}
