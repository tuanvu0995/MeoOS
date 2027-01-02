/* Service files: the built-in definitions and the parser.
 *
 * A service file is "key = value" lines; "#" starts a comment line. The same text format is used for the
 * definitions built into the image (below) and for the files root puts in /etc/services.d. The parser works
 * in place on a buffer of at most SVC_FILE_MAX bytes and fills a fixed struct: no heap, no recursion.
 * An unknown key or a bad value makes the whole file invalid (the caller marks the service failed).
 *
 * Keys that only later stages act on (a unix socket) are checked here so that a file
 * written today stays valid; see docs/system/services-design.md for what they will do. */
#include "svc.h"
#include "lwip/ip4_addr.h"

/* The system's own services. They are part of the image, so nothing on the data partition can change them.
 * SERVICE() apps that are not named here get "start = boot, restart = always" (kernel/init.c). */
const struct svc_builtin svc_builtins[] = {
    { "console",  "exec = getty\nstart = boot\nrestart = always\nessential = yes\n" },
#ifndef CONFIG_NO_SSHD              /* make SSHD=0: an image without the SSH server */
    { "sshd",     "exec = sshd\nstart = demand\nlisten = tcp:22\nidle_exit = 60\nenabled = no\n" },
#endif
    { "httpd",    "exec = httpd\nstart = demand\nlisten = tcp:80\nidle_exit = 60\nenabled = no\n" },
    { "sharing",  "exec = sharesrv\nstart = boot\nrestart = on-failure\nenabled = no\n" },
    { "timesync", "exec = timesync\nstart = timer\ntimer = every 360m\n" },
    { "trash-clean", "exec = trash-clean\nstart = timer\ntimer = every 1440m\nuser = session\ncpu = low\n" },
    { "gui",      "exec = gui\nstart = boot\nrestart = always\nessential = yes\n" },
    { "syslogd",  "exec = syslogd\nstart = boot\nrestart = always\nessential = yes\n" },
    { "gpudesktop", "exec = gpudesktop\nstart = boot\nrestart = never\nafter = gui\n" },
};
const int svc_builtin_count = (int)(sizeof(svc_builtins) / sizeof(svc_builtins[0]));

static bool name_char(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }

bool svc_name_ok(const char *name)
{
    size_t n = strlen(name);
    if (!n || n >= SVC_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) if (!name_char(name[i])) return false;
    return true;
}

/* Index of word in a space-separated list of choices, or -1 */
static int choice(const char *word, const char *list)
{
    size_t n = strlen(word);
    int i = 0;
    for (const char *p = list; n && *p; i++) {
        size_t len = strcspn(p, " ");
        if (len == n && !strncmp(p, word, n)) return i;
        p += len;
        p += strspn(p, " ");
    }
    return -1;
}

/* "<number><unit>" with one of the given unit letters, number between lo and hi */
static bool number_unit(const char *v, const char *units, uint32_t lo, uint32_t hi)
{
    char digits[12];
    uint32_t n;
    size_t len = strspn(v, "0123456789");
    if (!len || len >= sizeof(digits)) return false;
    memcpy(digits, v, len);
    digits[len] = 0;
    if (*units) {
        if (!v[len] || !strchr(units, v[len]) || v[len + 1]) return false;
    } else if (v[len]) return false;
    return parse_u32(digits, &n) && n >= lo && n <= hi;
}

/* "tcp:[<address>:]<port>", or "unix:<path>" (needs local sockets: *later) */
static bool listen_value(const char *v, struct svc_def *d)
{
    if (!strncmp(v, "unix:/", 6)) return !strchr(v, ' ');        /* port stays 0 */
    if (strncmp(v, "tcp:", 4)) return false;
    v += 4;
    const char *colon = strchr(v, ':');
    if (colon) {
        char host[16];
        size_t len = (size_t)(colon - v);
        ip4_addr_t ip;
        if (!len || len >= sizeof(host)) return false;
        memcpy(host, v, len);
        host[len] = 0;
        if (!ip4addr_aton(host, &ip)) return false;
        d->listen_addr = ip.addr;
        v = colon + 1;
    }
    uint32_t port;
    if (!number_unit(v, "", 1, 65535) || !parse_u32(v, &port)) return false;
    d->listen_port = (uint16_t)port;
    return true;
}

/* "every <n>m", or five fields as in /etc/crontab */
static bool timer_value(const char *v, struct svc_def *d)
{
    if (!strncmp(v, "every ", 6)) {
        char digits[8];
        size_t len = strspn(v + 6, "0123456789");
        if (!number_unit(v + 6, "m", 1, 44640) || len >= sizeof(digits)) return false;
        memcpy(digits, v + 6, len);
        digits[len] = 0;
        if (!parse_u32(digits, &d->every_s)) return false;
        d->every_s *= 60;
        return true;
    }
    d->every_s = 0;
    const char *rest = cron_parse(v, &d->sched);
    return rest && !*rest;
}

static bool after_list(const char *v, struct svc_def *d)
{
    d->nafter = 0;
    while (*v) {
        size_t len = strcspn(v, " \t");
        if (len >= SVC_NAME_MAX || d->nafter == SVC_AFTER_MAX) return false;
        memcpy(d->after[d->nafter], v, len);
        d->after[d->nafter][len] = 0;
        if (!svc_name_ok(d->after[d->nafter])) return false;
        d->nafter++;
        v += len;
        v += strspn(v, " \t");
    }
    return d->nafter > 0;
}

int svc_parse(char *text, struct svc_def *d, bool builtin)
{
    static const char keys[] = "exec args user start listen timer after restart mem_max cpu idle_exit log_max enabled essential";
    enum { K_EXEC, K_ARGS, K_USER, K_START, K_LISTEN, K_TIMER, K_AFTER, K_RESTART, K_MEM_MAX, K_CPU, K_IDLE_EXIT,
           K_LOG_MAX, K_ENABLED, K_ESSENTIAL };
    const char *exec = NULL, *args = "";
    bool have_listen = false, have_timer = false;
    int lineno = 0, c = 0;
    memset(d, 0, sizeof(*d));
    d->restart = SR_ON_FAILURE;
    d->enabled = true;
    for (char *line = text, *next; *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0; else next = line + strlen(line);
        lineno++;
        line += strspn(line, " \t");
        if (!*line || *line == '#' || *line == '\r') continue;
        char *v = strchr(line, '=');
        if (!v) return lineno;
        char *end = v;
        while (end > line && (end[-1] == ' ' || end[-1] == '\t')) end--;
        *end = 0;
        v++;
        v += strspn(v, " \t");
        for (end = v + strlen(v); end > v && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'); ) *--end = 0;
        bool ok = *v != 0;
        switch (choice(line, keys)) {
        case K_EXEC:      exec = v; ok = ok && !strchr(v, ' ') && !strchr(v, '\t'); break;
        case K_ARGS:      args = v; break;
        case K_USER:
            if (!strcmp(v, "session")) { ok = builtin; d->session = true; }     /* never from a file on disk */
            else { ok = ok && strlen(v) < sizeof(d->user); if (ok) strlcpy(d->user, v, sizeof(d->user)); }
            break;
        case K_START:     ok = (c = choice(v, "manual boot demand timer login")) >= 0; d->start = (uint8_t)c; break;
        case K_LISTEN:    ok = have_listen = listen_value(v, d); break;
        case K_TIMER:     ok = have_timer = timer_value(v, d); break;
        case K_AFTER:     ok = after_list(v, d); break;
        case K_RESTART:   ok = (c = choice(v, "never on-failure always")) >= 0; d->restart = (uint8_t)c; break;
        case K_MEM_MAX:   ok = number_unit(v, "KM", 1, 1048576);
                          if (ok) {
                              uint32_t n = (uint32_t)atoi(v);
                              d->mem_pages = strchr(v, 'M') ? (n > 4096 ? 1048576 : n * 256) : (n + 3) / 4;
                          }
                          break;
        case K_CPU:       ok = (c = choice(v, "normal low")) >= 0; d->low = c == 1; break;
        case K_IDLE_EXIT: ok = number_unit(v, "", 0, 86400) && parse_u32(v, &d->idle_exit); break;
        case K_LOG_MAX:   ok = number_unit(v, "K", 4, 1024); if (ok) d->log_max = (uint32_t)atoi(v) * 1024; break;
        case K_ENABLED:   ok = (c = choice(v, "no yes")) >= 0; d->enabled = c == 1; break;
        case K_ESSENTIAL: ok = builtin && (c = choice(v, "no yes")) >= 0; d->essential = c == 1; break;
        default:          ok = false;
        }
        if (!ok) return lineno;
    }
    /* What the file as a whole must say is reported on the line after its last one */
    if (!exec || (d->start == SS_DEMAND && !have_listen) || (d->start == SS_TIMER && !have_timer)) return lineno + 1;
    if (d->session && d->start != SS_TIMER) return lineno + 1;
    int n = ksnprintf(d->cmd, sizeof(d->cmd), *args ? "%s %s" : "%s", exec, args);
    if (n >= (int)sizeof(d->cmd)) return lineno + 1;
    if (d->start == SS_LOGIN || (d->start == SS_DEMAND && !d->listen_port)) d->later = true;
    return 0;
}
