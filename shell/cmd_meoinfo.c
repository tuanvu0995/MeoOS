/* meoinfo: the MeoOS cat and a summary of the system next to it (docs/system/shell-commands.md) */
#include "kernel.h"
#include "shell.h"
#include "vfs.h"
#include "hal.h"
#include "driver.h"
#include "pkg.h"
#include "pty.h"
#include "users.h"
#include "winscale.h"

/* The boot logo (gui/splash_logo.c) scaled down to 24 by 12 characters of ASCII, all the Terminal's font has */
static const char *const logo[] = {
    "",
    "   -*-      ::",
    "  =@@@%++==%@@.",
    " .@@@@@@@@@@@@==*##*+.",
    " *@@+::*@@+=#@@@@@@@@@=",
    " @@@   :@%. =@@@@@@@@@@",
    " @@@@#%@@@@@@@@@@@@@@@@",
    " +@@@@@@@@@@@@@@@@@@@@+",
    "  #@@@@@@@@@@@@@@+#@@#",
    "   =%@%=-=**#*+-:*@@=",
    "       +@%****%@@#=",
    "        .-====-:",
};
#define LOGO_ROWS  ((int)(sizeof(logo) / sizeof(logo[0])))
#define LOGO_MIN_COLS 72        /* a narrower terminal gets the text alone */

#define ACCENT "\x1b[1;33m"
#define RESET  "\x1b[0m"

/* The summary is printed a row at a time, each next to its row of the logo */
struct info {
    struct tty *t;
    bool colour, art;
    int row;
};

static void begin_row(struct info *in)
{
    if (in->art) {
        const char *l = in->row < LOGO_ROWS ? logo[in->row] : "";
        /* 27: the widest row of the logo and the space to the text; tprintf takes no "*" width */
        tprintf(in->t, "%s%-27s%s", in->colour ? ACCENT : "", l, in->colour ? RESET : "");
    }
    in->row++;
}

static void field(struct info *in, const char *label, const char *value)
{
    begin_row(in);
    tprintf(in->t, "%s%s%s: %s\n", in->colour ? ACCENT : "", label, in->colour ? RESET : "", value);
}

static void host_name(char *out, size_t n)
{
    strlcpy(out, "meoos", n);
    int fd = vfs_open("/etc/hostname", VO_READ);
    if (fd < 0) return;
    char b[64];
    int len = vfs_read(fd, b, sizeof(b) - 1);
    vfs_close(fd);
    while (len > 0 && (b[len - 1] == '\n' || b[len - 1] == ' ')) len--;
    if (len <= 0) return;
    b[len] = 0;
    strlcpy(out, b, n);
}

static void uptime_text(char *out, size_t n)
{
    uint32_t min = ticks / TICK_HZ / 60;
    uint32_t days = min / 1440, hours = min / 60 % 24;
    min %= 60;
    if (days) ksnprintf(out, n, "%u d %u h %u min", (unsigned)days, (unsigned)hours, (unsigned)min);
    else if (hours) ksnprintf(out, n, "%u h %u min", (unsigned)hours, (unsigned)min);
    else ksnprintf(out, n, "%u min", (unsigned)min);
}

static void cpu_text(char *out, size_t n)
{
    unsigned mhz = platform_cpu_mhz();                  /* 0: not known (an emulated machine) */
    int len = ksnprintf(out, n, "%s (%d)", cpus[0].name, smp_ncpus);
    if (mhz && len < (int)n) ksnprintf(out + len, n - len, " @ %u.%02u GHz", mhz / 1000, mhz % 1000 / 10);
}

static const char *gpu_maker(const struct driver_device *d)
{
    if (d->bus == DEVICE_BUS_VIRTIO) return "virtio-gpu";
    switch (d->vendor) {
    case 0x8086: return "Intel";
    case 0x10de: return "NVIDIA";
    case 0x1002: return "AMD";
    case 0x1234: return "QEMU VGA";
    default:     return "PCI display";
    }
}

/* Every graphics adapter: a PCI display controller, or a virtio GPU (virtio id 16). "" if there is none. */
static void gpu_text(char *out, size_t n)
{
    struct driver_device dev[DRIVER_DEVICES_MAX];
    unsigned found = hardware_devices(dev, DRIVER_DEVICES_MAX);
    int len = 0;
    out[0] = 0;
    for (unsigned i = 0; i < found && len < (int)n; i++) {
        const struct driver_device *d = &dev[i];
        bool is_virtio = d->bus == DEVICE_BUS_VIRTIO;
        if (is_virtio ? d->device != 16 : d->class != 0x03) continue;
        len += ksnprintf(out + len, n - len, "%s%s", len ? ", " : "", gpu_maker(d));
        if (!is_virtio && len < (int)n)
            len += ksnprintf(out + len, n - len, " [%04x:%04x]", d->vendor, d->device);
    }
}

static void disk_text(char *out, size_t n)
{
    uint32_t block;
    uint64_t blocks, used;
    out[0] = 0;
    if (vfs_statfs(&block, &blocks, &used)) return;
    unsigned used_mb = (unsigned)(used * block >> 20), total_mb = (unsigned)(blocks * block >> 20);
    ksnprintf(out, n, "%u MiB / %u MiB (%s)", used_mb, total_mb, vfs_fsname());
}

static int package_count(void)
{
    struct pkg_info p;
    int n = 0;
    while (pkg_list(n, &p) == PKG_OK) n++;
    return n;
}

int cmd_meoinfo(struct tty *t, int argc, char **argv)
{
    (void)argv;
    if (argc != 1) { tputs(tty_err(t), "usage: meoinfo\n"); return 2; }

    int cols = 0, rows = 0;
    if (!tty_winsize(t, &cols, &rows)) cols = t->cols;  /* 0: not known, as on the serial console */
    struct info in = { .t = t, .colour = t->ansi, .art = !cols || cols >= LOGO_MIN_COLS };

    char value[128], host[64];
    struct user u;
    uint16_t uid = current_task->uid;
    host_name(host, sizeof(host));
    if (user_by_uid(uid, &u)) ksnprintf(u.name, sizeof(u.name), "%u", (unsigned)uid);

    begin_row(&in);
    tprintf(t, "%s%s%s@%s%s%s\n", in.colour ? ACCENT : "", u.name, in.colour ? RESET : "",
            in.colour ? ACCENT : "", host, in.colour ? RESET : "");
    size_t dashes = strlen(u.name) + 1 + strlen(host);
    if (dashes > sizeof(value) - 1) dashes = sizeof(value) - 1;
    memset(value, '-', dashes);
    value[dashes] = 0;
    begin_row(&in);
    tprintf(t, "%s\n", value);

    field(&in, "OS", "MeoOS " C3OS_VERSION " " ARCH_NAME);
    ksnprintf(value, sizeof(value), "c3 " C3OS_VERSION " (build %s)", os_build);
    field(&in, "Kernel", value);
    uptime_text(value, sizeof(value));
    field(&in, "Uptime", value);
    ksnprintf(value, sizeof(value), "%d installed", package_count());
    field(&in, "Packages", value);
    field(&in, "Shell", "sh");
    int w, h;
    win_screen_pixels(&w, &h);
    ksnprintf(value, sizeof(value), "%dx%d", w, h);
    field(&in, "Resolution", value);
    cpu_text(value, sizeof(value));
    field(&in, "CPU", value);
    gpu_text(value, sizeof(value));
    if (value[0]) field(&in, "GPU", value);
    ksnprintf(value, sizeof(value), "%u MiB / %u MiB", (unsigned)(mem_used_kb() / 1024), (unsigned)(mem_total_kb() / 1024));
    field(&in, "Memory", value);
    disk_text(value, sizeof(value));
    if (value[0]) field(&in, "Disk", value);

    while (in.art && in.row < LOGO_ROWS) { begin_row(&in); tputs(t, "\n"); }
    return 0;
}
